// Changed by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef ABSTRACT_STREAM_READER_H_
#define ABSTRACT_STREAM_READER_H_

#include <fs/file.h>

#include <string>

#include "abstractDemuxer.h"
#include "avCodecs.h"
#include "avPacket.h"
#include "pesPacket.h"
#include "streamDiscoveryData.h"

// Abstract class for reading codec data from a file
// Used to synchronize and mux data streams
// PTS and DTS of the returned AV packet is measured in nanoseconds.

static constexpr int PTS_CONST_OFFSET = 0;

// A pause that the picture closed with the sound: how long it was (internal ticks), and the time of the source it
// ended at (INT64_MIN: not known), as the demuxer counts it, or for a track of sound in ns from its first PES
struct ClosedAt
{
    int64_t length;
    int64_t end;
};

class AbstractStreamReader : public BaseAbstractStreamReader
{
   public:
    enum class ContainerType
    {
        ctNone,
        ctEVOB,
        ctVOB,
        ctM2TS,
        ctTS,
        ctMKV,
        ctMOV,
        ctSUP,
        ctLPCM,
        ctSRT,
        ctMultiH264,
        ctExternal
    };

    static constexpr int NEED_MORE_DATA = 1;
    static constexpr int INTERNAL_READ_ERROR = 2;
    AbstractStreamReader()
        : m_flags(0),
          m_containerType(ContainerType::ctNone),
          m_timeOffset(0),
          m_buffer(nullptr),
          m_curPos(nullptr),
          m_bufEnd(nullptr),
          m_streamIndex(0),
          m_tmpBufferLen(0),
          m_demuxMode(false),
          m_secondary(false)
    {
    }

    ~AbstractStreamReader() override = default;
    virtual int64_t getProcessedSize() = 0;

    // How many frames this reader actually got out of the source. -1 means it does not count them,
    // so nothing can be concluded. Zero means it read the file and recognised nothing in it, which
    // is what a track named with the wrong codec looks like from here.
    [[nodiscard]] virtual int64_t getDeliveredFrames() const { return -1; }
    virtual void setBuffer(uint8_t* data, const uint32_t dataLen, bool lastBlock = false)
    {
        m_curPos = m_buffer = data;
        m_bufEnd = m_buffer + dataLen;
    }
    virtual int getTmpBufferSize() { return MAX_AV_PACKET_SIZE; }
    virtual int readPacket(MediaPacket& avPacket) = 0;
    virtual int flushPacket(MediaPacket& avPacket) = 0;
    virtual int getTSDescriptor(uint8_t* dstBuff, bool blurayMode, bool hdmvDescriptors) { return 0; }
    [[nodiscard]] virtual int getStreamHDR() const { return 0; }
    virtual void writePESExtension(PESPacket* pesPacket, const MediaPacket& avPacket) {}
    virtual void setStreamIndex(const int index) { m_streamIndex = index; }
    [[nodiscard]] int getStreamIndex() const { return m_streamIndex; }
    // The source this reader was given, so a failure part way through a file can say WHICH file
    // it was reading. A reader that is never told keeps an empty name and says nothing extra.
    void setStreamName(const std::string& name) { m_streamName = name; }
    [[nodiscard]] const std::string& getStreamName() const { return m_streamName; }
    virtual void setTimeOffset(const int64_t offset) { m_timeOffset = offset; }
    // A gap in the track's times: the frame that comes atNs after the track's first frame on the reader's own clock,
    // and every frame after it, come gapNs later (a part of a join with less sound than picture). A reader that
    // counts its times by frames keeps it; the others do not take gaps.
    virtual void addTimeGap(int64_t atNs, int64_t gapNs) {}
    // The same gap, placed by the data: the frame that begins at or after byte atByte of the data given to the
    // reader is the first after the gap, and it comes toNs after the track's first frame. A reader that counts its
    // frames from the data keeps it exactly; the others take it as the gap (atNs, gapNs). A PES mark (gapNs < 0,
    // AbstractDemuxer::PES_MARK) is no gap: only a reader that counts its frames from the data takes it.
    virtual void addTimeJump(int64_t atByte, int64_t toNs, int64_t atNs, int64_t gapNs)
    {
        if (gapNs >= 0)
            addTimeGap(atNs, gapNs);
    }
    // Where a core frame or a unit of TrueHD is that begins behind a joint (AbstractDemuxer::FramePlace), before the
    // reader gets its data
    virtual void addFramePlace(const AbstractDemuxer::FramePlace& place) {}
    // So many bytes of the track are damaged, and are not given to the reader: it counts them with those it cannot use
    virtual void addDamagedBytes(int64_t bytes) {}
    // How far PES marks moved the clock on since asked last, in internal ticks (SimplePacketizerReader): the packet
    // after such a gap waits for the other streams as after the gap of a join (METADemuxer)
    virtual int64_t takeMarkGap() { return 0; }
    // The data of the next setBuffer begins a later file of a join of files read one after the other
    virtual void onJoinedFileStart() {}
    // The track waited for the other streams of its file (its read answered DATA_DELAYED), and the next setBuffer
    // brings its first data behind that wait
    virtual void afterWait() {}
    // The packet given last is a piece of a longer one, and more of it follows with the same times (a PGS segment over
    // 32 KB): the muxers join the pieces to one PES, or one record of a demux, only while no packet of another track
    // comes between them, and METADemuxer reads such a track on before any other. A reader that hands out the packets
    // of a reader it holds answers as that one does.
    [[nodiscard]] virtual bool morePiecesFollow() const { return false; }
    // The same, placed by the data: a later file of a join begins at byte atByte of the data given to the reader (a
    // join of transport streams or Matroska files, which their demuxer reads as one stream)
    virtual void addJoinStart(int64_t atByte) {}
    unsigned m_flags;
    virtual const CodecInfo& getCodecInfo() = 0;  // get codecInfo struct. (CodecID, codec name)
    void setSrcContainerType(const ContainerType containerType) { m_containerType = containerType; }
    [[nodiscard]] ContainerType getSrcContainerType() const { return m_containerType; }
    virtual bool beforeFileCloseEvent(File& file) { return true; }
    virtual void onSplitEvent() {}
    virtual void setDemuxMode(const bool value) { m_demuxMode = value; }
    virtual bool isPriorityData(MediaPacket* packet) { return false; }
    [[nodiscard]] virtual bool needSPSForSplit() const { return false; }
    virtual bool isSecondary() { return m_secondary; }
    // Why a track of the right codec gave no frame at all, when the reader can tell (a stream that lacks a unit every
    // stream of its codec has); empty when it cannot, and the usual reason, a wrong codec on the meta line, is given
    [[nodiscard]] virtual std::string emptyTrackReason() const { return {}; }
    void setIsSecondary(const bool value) { m_secondary = value; }
    void setPipParams(const PIPParams& params) { m_pipParams = params; }
    [[nodiscard]] PIPParams getPipParams() const { return m_pipParams; }

    /// Pre-populate internal state from discovery-phase metadata so that
    /// getTSDescriptor(), getStreamInfo(), etc. return correct values from the
    /// very first packet.  Default is a no-op; stream readers that have
    /// late-initialized properties override this.
    virtual void applyDiscoveryData(const StreamDiscoveryData& /*data*/) {}

   protected:
    ContainerType m_containerType;
    int64_t m_timeOffset;
    uint8_t* m_buffer;
    uint8_t* m_curPos;
    uint8_t* m_bufEnd;
    int m_streamIndex;
    std::string m_streamName;
    int64_t m_tmpBufferLen;
    bool m_demuxMode;
    bool m_secondary;

    PIPParams m_pipParams;
};

#endif
