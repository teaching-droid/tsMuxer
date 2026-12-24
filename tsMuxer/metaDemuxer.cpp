// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "metaDemuxer.h"

#include <fs/directory.h>
#include <fs/discImage.h>
#include <fs/nameAlias.h>
#include <fs/systemlog.h>

#include <fs/textfile.h>
#include <types/types.h>
#ifndef _WIN32
#include <unistd.h>
#endif
#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <filesystem>
#include <functional>
#include <memory>
#include <set>
#include <sstream>

static bool isKnownTrackParam(const std::string& name);

#include "aacStreamReader.h"
#include "ac3StreamReader.h"
#include "alacStreamReader.h"
#include "assFile.h"
#include "audioConvert.h"
#include "av1StreamReader.h"
#include "avCodecs.h"
#include "bufferedReaderManager.h"
#include "combinedH264Demuxer.h"
#include "discTitles.h"
#include "doviLib.h"
#include "dtsStreamReader.h"
#include "dvLayerPicture.h"
#include "dvbSubStreamReader.h"
#include "dvdTitles.h"
#include "encryptedInput.h"
#include "flacStreamReader.h"
#include "h264StreamReader.h"
#include "hevcDolbyVisionFilter.h"
#include "hevcStreamReader.h"
#include "igStreamReader.h"
#include "lpcmStreamReader.h"
#include "matroskaDemuxer.h"
#include "mkvCopyStreamReader.h"
#include "mlpStreamReader.h"
#include "movDemuxer.h"
#include "mpeg2StreamReader.h"
#include "mpegAudioStreamReader.h"
#include "mpegStreamReader.h"
#include "nalUnits.h"
#include "oggFile.h"
#include "opusStreamReader.h"
#include "pgsStreamReader.h"
#include "programStreamDemuxer.h"
#include "srtStreamReader.h"
#include "subTrackFilter.h"
#include "textSubtitles.h"
#include "trueHDAC3MergeReader.h"
#include "tsDemuxer.h"
#include "tsMuxer.h"
#include "utf8Converter.h"
#include "vc1StreamReader.h"
#include "videoCopyStreamReader.h"
#include "vodCoreException.h"
#include "vod_common.h"
#include "vorbisStreamReader.h"
#include "vpxStreamReader.h"
#include "vvcStreamReader.h"
#include "wavpackStreamReader.h"
#include "wvttCopy.h"

extern "C"
{
#include "zlib.h"
}

// ** A NAME THAT IS NOT UTF-8 IS A NAME TOO. ** On Windows the path of a name was made from its bytes as UTF-8, which
// ends with an exception for bytes that are none: a meta file saved in the code page of the system (as older versions
// of the window wrote it), with a letter outside ASCII in the name of a source. The mux ended there with the bare line
// "No mapping for the Unicode character exists in the target multi-byte code page." and exit 2, though the file opens
// by that name (File::open takes such a name by the code page, toWide). The path is made as a file is opened: from
// UTF-8, and from the code page of the system for a name that is not UTF-8; a UTF-8 name gives the path it gave. The
// other way a path is turned into text as the names of files are (toUtf8), which cannot end with an exception either.
static std::filesystem::path pathOfName(const std::string& name)
{
#ifdef _WIN32
    return {toWide(name).data()};
#else
    return {std::u8string(name.begin(), name.end())};
#endif
}

// The path a file is opened by: on Windows a long one takes the form Windows reads at any length (windowsPath)
static std::filesystem::path pathOfFile(const std::string& name)
{
#ifdef _WIN32
    return pathOfName(windowsPath(name));
#else
    return pathOfName(name);
#endif
}

static std::string textOfPath(const std::filesystem::path& path, const bool generic = false)
{
#ifdef _WIN32
    return toUtf8(generic ? path.generic_wstring().c_str() : path.c_str());
#else
    const std::u8string u = generic ? path.generic_u8string() : path.u8string();
    return {u.begin(), u.end()};
#endif
}

#ifdef _WIN32
// ** A LINE IS READ IN THE CODE PAGE FIELD BY FIELD. ** A meta line was read in the code page of the system as a whole
// where any of it was not UTF-8, so a line with a UTF-8 name and a code-page letter in another field (a track-name=
// written by another tool) garbled the name: "Can't open file". Each field (between commas or the + of a join outside
// quotes) and each quoted name is read on its own: in UTF-8 where it is UTF-8, else in the code page; ASCII stays.
static std::string utf8OfMetaLine(const std::string& line)
{
    std::string out;
    size_t from = 0;
    bool quoted = false;
    const auto piece = [&](const size_t to)
    {
        const std::string part = line.substr(from, to - from);
        const bool ascii = std::all_of(part.begin(), part.end(), [](const char c) { return (c & 0x80) == 0; });
        out += ascii ? part : toUtf8(toWide(part).data());
    };
    for (size_t i = 0; i < line.size(); ++i)
    {
        const char c = line[i];
        if (c == '"' || (!quoted && (c == ',' || c == '+')))
        {
            piece(i);
            out += c;
            from = i + 1;
            if (c == '"')
                quoted = !quoted;
        }
    }
    piece(line.size());
    return out;
}
#endif

// The names and the byte layout are fixed by the muxer that writes them, and stated in the
// manifest that travels beside them.
static const char DV_RPU_ATTACHMENT[] = "dv-original-rpu.bin";
static const char DV_RPU_PTS_ATTACHMENT[] = "dv-original-rpu-pts.bin";
// The manifest's own name is MANIFEST_ATTACHMENT_NAME, in nalUnits.h, because the demuxer reads
// the same file for the framing rule.

// One "  key   value" line out of the manifest. Defined once in nalUnits.cpp, because the demuxer
// reads the same manifest to frame its own output.
static std::string manifestValue(const std::string& text, const std::string& key) { return dvManifestValue(text, key); }

// Load the disc's own RPUs out of a profile 8.1 carrier and hand them to the splitter.
//
// A file with no manifest is an ordinary profile 7 merged track: it carries its originals inline
// and there is nothing to restore, so this does nothing at all and the split behaves as before.
//
// A file WITH a manifest is making a promise, and every part of that promise is checked here
// rather than trusted: the attachments are present, they are the size and the checksum the
// manifest states, there is one timestamp per entry, and the order is the one claimed. The
// manifest itself says a mismatch must be refused rather than guessed, because the result would be
// a disc that looks right and is wrong.
// Audio or video of a transport stream that begins after the first DETECT_STREAM_BUFFER_SIZE bytes, as the sound of a
// recording that starts a minute after its picture, was "Can't detect stream type" though its PMT names it. Such a
// track is read on alone after that window, until it has enough data to be told, the file ends, or LATE_LIMIT more
// bytes are read. Subtitles are left out: they are often far apart, and they are told by their stream type.
// The same for the audio and video tracks of a Matroska file, whose late track was "Can't detect stream type" as well,
// and had no Stream delay.
static void readLateTracks(AbstractDemuxer* demuxer, DemuxedData& demuxedData,
                           const std::map<int32_t, TrackInfo>& acceptedPidMap, int64_t& discardedSize)
{
    static constexpr int64_t LATE_LIMIT = 1024LL * 1024 * 1024;
    static constexpr size_t ENOUGH = 256 * 1024;
    const auto* mkv = dynamic_cast<MatroskaDemuxer*>(demuxer);
    if ((dynamic_cast<TSDemuxer*>(demuxer) == nullptr && mkv == nullptr) || demuxer->getFileBlockSize() == 0)
        return;
    PIDSet late;
    for (const auto& [pid, info] : acceptedPidMap)
    {
        const int t = info.m_trackType;
        const bool audioOrVideo = mkv ? mkv->isAudioOrVideo(pid)
                                      : t == 0x01 || t == 0x02 || t == 0x03 || t == 0x04 || t == 0x0f || t == 0x10 ||
                                            t == 0x1b || t == 0x20 || t == 0x24 || t == 0x33 || t == 0xea ||
                                            (t >= 0x80 && t <= 0x88) || t == 0xa1 || t == 0xa2;
        const auto data = demuxedData.find(pid);
        if (audioOrVideo && (data == demuxedData.end() || data->second.size() == 0))
            late.insert(pid);
    }
    // The demuxer keeps the tracks it was first asked for, so the others are cut back to what the window gave them
    // after every block: they would otherwise hold up to LATE_LIMIT in memory.
    std::map<int32_t, unsigned> kept;
    for (const auto& [pid, info] : acceptedPidMap)
        if (late.count(pid) == 0)
            kept[pid] = demuxedData.count(pid) ? static_cast<unsigned>(demuxedData[pid].size()) : 0;
    for (int64_t read = 0; !late.empty() && read < LATE_LIMIT; read += demuxer->getFileBlockSize())
    {
        const int rez = demuxer->simpleDemuxBlock(demuxedData, late, discardedSize);
        for (const auto& [pid, size] : kept)
            if (const auto data = demuxedData.find(pid); data != demuxedData.end())
                data->second.resize(size);
        if (rez == BufferedReader::DATA_EOF)
            break;
        for (auto pid = late.begin(); pid != late.end();)
            pid = demuxedData[*pid].size() >= ENOUGH ? late.erase(pid) : std::next(pid);
    }
}

// The first coded picture of an HEVC elementary stream is a random access picture (IDR, CRA or BLA); -1 while the data
// holds no slice
static int hevcStartsAtRandomAccess(StreamData& es)
{
    uint8_t* const end = es.data() + es.size();
    for (uint8_t* nal = NALUnit::findNextNAL(es.data(), end); nal < end; nal = NALUnit::findNextNAL(nal, end))
    {
        const int type = (*nal >> 1) & 0x3f;
        if (type < 32)  // the first slice
            return type >= 16 && type <= 23 ? 1 : 0;
    }
    return -1;
}

// The same for the HEVC stream of a transport stream file
static bool tsHevcStartsAtRandomAccess(const BufferedReaderManager& readManager, const std::string& fileName,
                                       const int pid)
{
    TSDemuxer probe(readManager, "");
    probe.openFile(fileName);
    std::map<int32_t, TrackInfo> tracks;
    probe.getTrackList(tracks);
    if (probe.getFileBlockSize() == 0)
        return false;
    DemuxedData demuxedData;
    const PIDSet video{pid};
    int64_t discardedSize = 0;
    // as far as the listing reads at first (DetectStreamReader), so that the two take the same rule; a track that
    // begins later, which the listing reads on for (readLateTracks), is not looked at here
    const int64_t blocks = DETECT_STREAM_BUFFER_SIZE / probe.getFileBlockSize();
    for (int64_t block = 0; block < blocks; block++)
    {
        const bool eof = probe.simpleDemuxBlock(demuxedData, video, discardedSize) == BufferedReader::DATA_EOF;
        if (const int randomAccess = hevcStartsAtRandomAccess(demuxedData[pid]); randomAccess >= 0)
            return randomAccess == 1;
        if (eof)
            break;
    }
    return false;
}

// Where a stream of a transport stream file starts against the first picture of its video that is shown, in 90 kHz
// ticks (TSDemuxer::getTrackStart); 0 where the stream or the video is not found as far as the listing looks for a
// track that starts late. Only the PES headers are read: no stream is handed on.
// ** THE TRACKS OF A FILE WITHOUT VIDEO KEEP THEIR PLACES. ** A file of sound alone was muxed with every track from 0:
// two tracks 200 ms apart in the file, listed so, came out at the same time where the meta file gave no timeshift=
// (one written by hand). Such a track starts now where the listing says, against the first time of the file
// (TSDemuxer::getTrackStartInFile).
//
// The video readers time the pictures from the first one shown. H.264 and MPEG-2 show first the pictures that follow
// the first picture in decode order and are shown before it (an open GOP at the start of a cut), so that is the
// smallest PTS of the video. An HEVC stream that begins with a random access picture times the pictures shown before
// it before the start, as a decoder leaves them out (they refer to pictures before the cut): that is the PTS of the
// first video PES.
// The start of a track of a transport stream without video read (TSDemuxer::getTrackStartInFile), read as the listing
// reads it: its first 64 MB (or all of it), so that the first times of every track are settled, and further, up to
// 1 GB, for a track that starts later. A start more than 10 s before the start of its program's sound, or an hour or
// more after it, is not applied (said): the first PES of such a track is taken for one left over or damaged, as 0 was
// used before (TSDemuxer::getTrackStartInFile).
static constexpr int64_t TS_NO_VIDEO_LIMIT = 64LL * 1024 * 1024;
// how far the listing reads at most for a track that starts late: its 64 MB, and 1 GB more (readLateTracks)
static constexpr int64_t TS_LATE_LIMIT = TS_NO_VIDEO_LIMIT + 1024LL * 1024 * 1024;
static bool noVideoTrackStart(TSDemuxer& probe, const int pid, int64_t read, bool eof, int64_t& ticks,
                              bool* seen = nullptr)
{
    static constexpr int64_t LATE_LIMIT = TS_LATE_LIMIT;
    DemuxedData demuxedData;
    const PIDSet none;
    int64_t discardedSize = 0;
    for (; !eof && read < LATE_LIMIT; read += probe.getFileBlockSize())
    {
        if (read >= TS_NO_VIDEO_LIMIT && probe.trackStartSettled(pid) && probe.getTrackStartInFile(pid, ticks))
            break;
        eof = probe.simpleDemuxBlock(demuxedData, none, discardedSize) == BufferedReader::DATA_EOF;
    }
    bool farOff = false;
    if (!probe.getTrackStartInFile(pid, ticks, &farOff))
        return false;
    if (seen)
        *seen = true;  // its start is there, also where it is not taken
    if (farOff)
    {
        // in a multiplex: a program whose video carries nothing (scrambled, a placeholder), beside one with pictures
        const char* where = probe.videoPesRead() > 0 ? "program whose video is not read" : "file without video";
        LTRACE(LT_WARN, 2,
               "Warning: track " << pid
                                 << " starts more than 10 s before the sound of its program, or an hour or more after "
                                    "it, in a "
                                 << where << ". Its start is not moved; give timeshift= on its line to place it.");
        return false;
    }
    return true;
}

// The first file of a join at or after index from that is not an empty file, which the reader steps over (the last one
// where all are empty), for what is read of a track before the mux (tsTrackStart, the ARIB captions, the TextST style)
static size_t joinFileWithData(const std::vector<std::string>& fileList, const size_t from = 0)
{
    size_t i = from;
    while (i + 1 < fileList.size() && TSDemuxer::isEmptyJoinFile(unquoteStr(trimStr(fileList[i])))) ++i;
    return i;
}

// The file a track of a join is probed in before the mux: the first one with data. An empty first file had the ARIB
// captions of the join refused as "holds no ARIB captions" (a TextST track of a join is refused before its probe). A
// pipe or a device that a later name is would be read by the probe and lose its data to the mux: the first name then,
// as before.
static std::string probedJoinFile(const std::vector<std::string>& fileList)
{
    const size_t at = joinFileWithData(fileList);
    const std::string name = unquoteStr(trimStr(fileList[at]));
    return at > 0 && TSDemuxer::isStreamFile(name) ? unquoteStr(trimStr(fileList[0])) : name;
}

static int64_t tsTrackStart(const BufferedReaderManager& readManager, const std::string& fileName, const int pid,
                            bool* known = nullptr, bool* noVideo = nullptr, bool* programOnly = nullptr,
                            bool* ofItsProgram = nullptr, bool* ofItsSound = nullptr, bool* holdsTrack = nullptr)
{
    if (known)
        *known = false;
    static constexpr int64_t LATE_LIMIT = TS_LATE_LIMIT;  // as the listing
    // the pictures shown before the first one follow it in decode order within the depth of the picture reordering,
    // at most 16 frames, or 32 fields
    static constexpr int64_t LEADING_PES = 34;
    TSDemuxer probe(readManager, "");
    probe.openFile(fileName);
    std::map<int32_t, TrackInfo> tracks;
    probe.getTrackList(tracks);
    if (holdsTrack)  // the track, or a video it would be measured against
        *holdsTrack = tracks.find(pid) != tracks.end() || probe.hasVideoStream();
    if (tracks.find(pid) == tracks.end() || probe.getFileBlockSize() == 0)
        return 0;
    DemuxedData demuxedData;
    const PIDSet none;
    int64_t discardedSize = 0;
    int64_t ticks = 0;
    int64_t read = 0;
    bool eof = false;
    if (probe.hasVideoStream())
        for (; read < LATE_LIMIT; read += probe.getFileBlockSize())
        {
            // ** THE START OF A TRACK FROM THE VIDEO OF ITS OWN PROGRAM. ** The probe stopped after 34 video PES of the
            // whole file. In a multiplex, those could all be of other programs: the sound of a program was measured
            // against the video of another one, on a clock hours away. It waits for 34 PES of its own program now.
            if (probe.programVideoPesRead(pid) >= LEADING_PES && probe.trackStartSettled(pid) &&
                probe.getTrackStart(pid, false, ticks))
                break;
            // the video of the track's program carries nothing as far as the listing reads: as a program without
            // video (scrambled, a placeholder), while another program has its pictures
            if (read >= TS_NO_VIDEO_LIMIT && probe.videoPesRead() > 0 && probe.programVideoPesRead(pid) == 0)
                break;
            if (probe.simpleDemuxBlock(demuxedData, none, discardedSize) == BufferedReader::DATA_EOF)
            {
                eof = true;
                break;
            }
        }
    // a video track the program map names that carries nothing up to the end, or the listing's limit (scrambled, a
    // placeholder): read as a file without video, as the listing measures it
    if (!probe.hasVideoStream() || probe.programVideoPesRead(pid) == 0)
    {
        bool seen = false;
        const bool found = noVideoTrackStart(probe, pid, read, eof, ticks, &seen);
        if (known)
            *known = found;
        // a file with no PES of the track and no picture (the subtitles of a recording alone) holds neither; one whose
        // start is refused as far off holds the track, and no later file is measured in its place
        if (holdsTrack)
            *holdsTrack = seen || probe.videoPesRead() > 0;
        if (noVideo)
            *noVideo = true;
        if (programOnly)
            *programOnly = probe.videoPesRead() > 0;
        return found ? ticks : 0;
    }
    const auto video = tracks.find(probe.programVideoPid(pid));
    const bool fromFirstPes = video != tracks.end() &&
                              video->second.m_trackType == static_cast<int>(StreamType::VIDEO_H265) &&
                              tsHevcStartsAtRandomAccess(readManager, fileName, video->first);
    const bool found = probe.getTrackStart(pid, fromFirstPes, ticks);
    if (known)
        *known = found;  // 0 can also be "not found": the name of a demuxed file tells the two apart (#259)
    // measured against the video of its own program, which is not the first video of the file (a multiplex)
    if (ofItsProgram)
        *ofItsProgram = video != tracks.end() && video->first != probe.firstVideoPid();
    // a program without video beside one with video (a radio service): against the earliest sound of its program
    if (ofItsSound)
        *ofItsSound = video == tracks.end() && probe.videoPesRead() > 0;
    return found ? ticks : 0;
}

// ** THE SOUND OF A FIRST FILE WITHOUT A PICTURE, AGAINST THE FIRST PICTURE OF THE JOIN. ** A recording split inside
// its sound lead, where the sound is sent up to 1.6 s ahead of its picture, has a first file of sound alone. Its start
// was measured in that file against its own earliest sound, which gave 0: the sound of the whole join came late by
// the time from its first sound to the first picture of the next file, 1.2 to 1.6 s. Where the sound of the next files
// runs on from it on one clock (the first PES of the track in each one within a second after the last one before),
// the start is measured against the first picture of the first file that has one, as in the recording before it was
// split. The join lays that picture after the span of the times of the files before it (TSDemuxer, m_prevFileLen),
// so the track is moved by the start less that span (ticks); start and laid are the two parts, for the line that says
// so. names: the file with the sound, then the later files of the join that have data, as they come. False where that
// cannot be told (a file read to its end only up to the listing's limit), or where the start lies more than 10 s from
// that picture: the start of the first file is kept then, as before.
static bool tsSoundBeforePicture(const BufferedReaderManager& readManager, const std::vector<std::string>& names,
                                 const int pid, int64_t& ticks, int64_t& start, int64_t& laid, std::string& pictureFile)
{
    static constexpr int64_t LATE_LIMIT = TS_LATE_LIMIT;
    static constexpr int64_t LEADING_PES = 34;  // as tsTrackStart
    static constexpr int64_t CLOCK_WRAP = 1LL << 33;
    const auto apart = [](const int64_t a, const int64_t b)  // a - b across a wrap
    {
        int64_t d = (a - b) % CLOCK_WRAP;
        if (d >= CLOCK_WRAP / 2)
            d -= CLOCK_WRAP;
        else if (d < -CLOCK_WRAP / 2)
            d += CLOCK_WRAP;
        return d;
    };
    int64_t soundStart = -1;  // the first time of the track in the first file
    int64_t soundEnd = -1;    // the last one read so far
    // the join lays the files without video one after another by the span of their times (TSDemuxer, m_prevFileLen),
    // and the picture of the next file after them: its sound starts against it so much later
    int64_t laidBefore = 0;
    for (const std::string& name : names)
    {
        TSDemuxer probe(readManager, "");
        probe.setNoteLastPts();
        probe.openFile(name);
        std::map<int32_t, TrackInfo> tracks;
        probe.getTrackList(tracks);
        if (tracks.find(pid) == tracks.end() || probe.getFileBlockSize() == 0)
            return false;
        DemuxedData demuxedData;
        const PIDSet none;
        int64_t discardedSize = 0;
        bool eof = false;
        for (int64_t read = 0; read < LATE_LIMIT && !eof; read += probe.getFileBlockSize())
        {
            // a file with a picture: until the start of the track is settled against it, as tsTrackStart
            int64_t settled = 0;
            if (probe.programVideoPesRead(pid) >= LEADING_PES && probe.trackStartSettled(pid) &&
                probe.getTrackStart(pid, false, settled))
                break;
            eof = probe.simpleDemuxBlock(demuxedData, none, discardedSize) == BufferedReader::DATA_EOF;
        }
        int64_t first = 0;
        int64_t last = 0;
        if (!probe.trackTimes(pid, first, last))
            return false;
        if (soundStart == -1)
            soundStart = first;
        else if (const int64_t step = apart(first, soundEnd); step <= 0 || step > 90000)
            return false;  // not the same sound on one clock
        if (probe.programVideoPesRead(pid) == 0)
        {
            if (!eof || probe.videoPesRead() > 0)
                return false;  // its end is not known, or another program has the pictures
            soundEnd = last;
            laidBefore += probe.pesSpan();
            continue;
        }
        const auto video = tracks.find(probe.programVideoPid(pid));
        const bool fromFirstPes = video != tracks.end() &&
                                  video->second.m_trackType == static_cast<int>(StreamType::VIDEO_H265) &&
                                  tsHevcStartsAtRandomAccess(readManager, name, video->first);
        const int64_t reference = probe.trackReference(pid, fromFirstPes);
        if (reference == -1)
            return false;
        // (the first picture as a file of its own holds its start, as the join does where no file before has video)
        start = apart(soundStart, reference);
        if (start < -10 * 90000 || start > 10 * 90000)
            return false;
        laid = laidBefore;
        ticks = start + laidBefore;
        pictureFile = name;
        return true;
    }
    return false;
}

// ** THE SOUND OF A PROGRAM STREAM STARTS WHERE THE FILE SAYS. ** A VOB or MPEG-PS file whose sound starts after its
// first picture (110 ms in a file of MPEG-2 video and MP2) was muxed with the sound from the first picture: it came
// that much early, in every output and in every version, where the meta file gave no timeshift= (a meta written by
// hand, a source given in place of the meta file). The window writes the listed delay as timeshift=, which hid it.
// The start of the track against the first picture the mux keeps, in 90 kHz ticks, as the listing gives it (Stream
// delay; ProgramStreamDemuxer::trackStartTicks), read until both are known and a few megabytes further, as the
// pictures shown before the first one come after it.
static int64_t psTrackStart(const BufferedReaderManager& readManager, const std::string& fileName, const int pid,
                            bool* known, int64_t* reference = nullptr, bool* referenceKnown = nullptr)
{
    *known = false;
    static constexpr int64_t LATE_LIMIT = 256LL * 1024 * 1024;
    static constexpr int64_t NO_VIDEO_LIMIT = 32LL * 1024 * 1024;  // a file of sound alone: no start against video
    static constexpr int64_t AFTER_BOTH = 4LL * 1024 * 1024;
    ProgramStreamDemuxer probe(readManager);
    probe.openFile(fileName);
    // nothing is demuxed: the times are noted for every PES (ProgramStreamDemuxer::noteStart), and the sound and
    // the sub-pictures are not read for this (nor say their notes again)
    const PIDSet none;
    DemuxedData demuxedData;
    int64_t discardedSize = 0;
    int64_t ticks = 0;
    int64_t read = 0;  // bytes of the file
    int64_t bothAt = -1;
    while (read < LATE_LIMIT)
    {
        demuxedData.clear();
        const int64_t before = probe.getDemuxedSize();
        const int rez = probe.simpleDemuxBlock(demuxedData, none, discardedSize);
        read += probe.getDemuxedSize() - before + discardedSize;
        if (rez == BufferedReader::DATA_EOF)
            break;
        if (!probe.videoStartSeen() && read >= NO_VIDEO_LIMIT)
            break;
        if (bothAt < 0 && probe.trackStartTicks(pid, ticks))
            bothAt = read;
        if (bothAt >= 0 && read - bothAt >= AFTER_BOTH)
            break;
    }
    *known = probe.trackStartTicks(pid, ticks);
    if (reference && referenceKnown)
        *referenceKnown = probe.videoReference(*reference);
    return *known ? ticks : 0;
}

// The time (90 kHz) the start of a track of a transport stream is measured against (tsTrackStart): the first
// picture the mux keeps. For the converted sound of the track (METADemuxer::convertLine).
static int64_t tsVideoReference(const BufferedReaderManager& readManager, const std::string& fileName, const int pid,
                                bool* known)
{
    *known = false;
    static constexpr int64_t LATE_LIMIT = TS_LATE_LIMIT;  // as the listing
    static constexpr int64_t LEADING_PES = 34;
    TSDemuxer probe(readManager, "");
    probe.openFile(fileName);
    std::map<int32_t, TrackInfo> tracks;
    probe.getTrackList(tracks);
    if (tracks.find(pid) == tracks.end() || probe.getFileBlockSize() == 0)
        return 0;
    DemuxedData demuxedData;
    const PIDSet none;
    int64_t discardedSize = 0;
    int64_t ticks = 0;
    int64_t read = 0;
    bool eof = false;
    if (probe.hasVideoStream())
        for (; read < LATE_LIMIT; read += probe.getFileBlockSize())
        {
            // the video of its own program, as tsTrackStart
            if (probe.programVideoPesRead(pid) >= LEADING_PES && probe.trackStartSettled(pid) &&
                probe.getTrackStart(pid, false, ticks))
                break;
            // the video of the track's program carries nothing as far as the listing reads: as a program without
            // video (scrambled, a placeholder), while another program has its pictures
            if (read >= TS_NO_VIDEO_LIMIT && probe.videoPesRead() > 0 && probe.programVideoPesRead(pid) == 0)
                break;
            if (probe.simpleDemuxBlock(demuxedData, none, discardedSize) == BufferedReader::DATA_EOF)
            {
                eof = true;
                break;
            }
        }
    // ** THE CONVERTED SOUND OF A FILE WITHOUT VIDEO KEEPS ITS PLACE TOO. ** Measured against the earliest sound of
    // its program, as the tracks the mux takes as they are (tsTrackStart): the converted track stayed at 0 while those
    // moved to their places.
    if (!probe.hasVideoStream() || probe.programVideoPesRead(pid) == 0)
    {
        if (!noVideoTrackStart(probe, pid, read, eof, ticks))
            return 0;
        const int64_t reference = probe.fileStartReference(pid);
        *known = reference != -1;
        return reference;
    }
    const auto video = tracks.find(probe.programVideoPid(pid));
    const bool fromFirstPes = video != tracks.end() &&
                              video->second.m_trackType == static_cast<int>(StreamType::VIDEO_H265) &&
                              tsHevcStartsAtRandomAccess(readManager, fileName, video->first);
    const int64_t reference = probe.trackReference(pid, fromFirstPes);
    *known = reference != -1;
    return reference;
}

static void loadDvOriginalRpus(AbstractDemuxer* demuxer, HevcDolbyVisionFilter* filter)
{
    std::vector<uint8_t> manifestBytes;
    if (demuxer == nullptr || !demuxer->getAttachment(MANIFEST_ATTACHMENT_NAME, manifestBytes))
        return;

    const std::string manifest(manifestBytes.begin(), manifestBytes.end());

    // How the source framed its NALs, if it was recorded. This is independent of Dolby Vision: an
    // ordinary profile 7 file carries the same line, and a file with nothing unusual to say carries
    // no manifest at all.
    const std::string scRule = manifestValue(manifest, "start-code");
    if (!scRule.empty())
        filter->setStartCodeRule(scRule);  // the demuxer reports it, once, for every path that uses it

    // The rest applies only to a profile 8.1 carrier. A manifest that carries nothing but the
    // framing rule has no RPU attachment and must not be treated as if it did.
    if (manifestValue(manifest, "rpu-attachment").empty())
        return;

    const std::string order = manifestValue(manifest, "rpu-order");
    if (order != "display")
        THROW(ERR_SOURCE, "Dolby Vision: this file states that its preserved original RPUs are in '"
                              << order << "' order, which this version does not know how to put back.")

    std::vector<uint8_t> rpuBytes;
    std::vector<uint8_t> ptsBytes;
    if (!demuxer->getAttachment(DV_RPU_ATTACHMENT, rpuBytes) ||
        !demuxer->getAttachment(DV_RPU_PTS_ATTACHMENT, ptsBytes))
        THROW(ERR_SOURCE,
              "Dolby Vision: this file says it preserves the original RPUs so the disc can be rebuilt, but the "
              "attachments holding them are missing. They are dropped by some tools when a file is copied.")

    const uint32_t rpuCrc =
        static_cast<uint32_t>(crc32(crc32(0, nullptr, 0), rpuBytes.data(), static_cast<uInt>(rpuBytes.size())));
    const uint32_t ptsCrc =
        static_cast<uint32_t>(crc32(crc32(0, nullptr, 0), ptsBytes.data(), static_cast<uInt>(ptsBytes.size())));
    char buf[16];
    snprintf(buf, sizeof(buf), "%08x", rpuCrc);
    if (manifestValue(manifest, "rpu-crc32") != buf)
        THROW(ERR_SOURCE,
              "Dolby Vision: the preserved original RPUs do not match the checksum this file records for them, so "
              "they have been altered and the disc is not rebuilt from them.")
    snprintf(buf, sizeof(buf), "%08x", ptsCrc);
    if (manifestValue(manifest, "pts-crc32") != buf)
        THROW(ERR_SOURCE,
              "Dolby Vision: the timestamps of the preserved original RPUs do not match the checksum this file "
              "records for them, so they have been altered and the disc is not rebuilt from them.")

    DvOriginalRpus originals;
    // Split on the four byte start code that separates the entries, keeping one buffer.
    for (size_t i = 0; i + 4 <= rpuBytes.size(); ++i)
    {
        if (rpuBytes[i] != 0 || rpuBytes[i + 1] != 0 || rpuBytes[i + 2] != 0 || rpuBytes[i + 3] != 1)
            continue;
        if (!originals.offsets.empty())
            originals.lengths.push_back(static_cast<uint32_t>(i - originals.offsets.back()));
        originals.offsets.push_back(static_cast<uint32_t>(i + 4));
        i += 3;
    }
    if (!originals.offsets.empty())
        originals.lengths.push_back(static_cast<uint32_t>(rpuBytes.size() - originals.offsets.back()));

    const size_t declared = static_cast<size_t>(strtoull(manifestValue(manifest, "rpu-count").c_str(), nullptr, 10));
    if (originals.offsets.size() != declared)
        THROW(ERR_SOURCE, "Dolby Vision: this file records " << declared << " preserved original RPUs but holds "
                                                             << originals.offsets.size()
                                                             << ", so the disc is not rebuilt from it.")

    if (ptsBytes.size() != originals.offsets.size() * 8)
        THROW(ERR_SOURCE,
              "Dolby Vision: this file preserves "
                  << originals.offsets.size() << " original RPUs but " << ptsBytes.size() / 8
                  << " timestamps for them, so they cannot be matched to pictures and the disc is not rebuilt.")

    originals.pts.reserve(ptsBytes.size() / 8);
    for (size_t i = 0; i + 8 <= ptsBytes.size(); i += 8)
    {
        int64_t value = 0;
        for (int b = 0; b < 8; ++b) value = (value << 8) | ptsBytes[i + b];
        originals.pts.push_back(value);
    }

    originals.data = std::move(rpuBytes);
    const size_t count = originals.offsets.size();
    filter->setOriginalRpus(std::move(originals));

    LTRACE(LT_INFO, 2,
           "Dolby Vision: this file was written as profile 8.1 and preserves the disc's own "
               << count
               << " RPUs. They are put back as the layers are separated, so the disc is rebuilt exactly rather "
                  "than from converted metadata.");
}

using namespace std;

// The mastering display and light levels the HEVC reader keeps for the disc (HDR10_metadata, global), as they are:
// a quiet look at a file puts them back after it, as it does the marks of V3_flags
static std::array<unsigned, 6> keptHdr10()
{
    std::array<unsigned, 6> out{};
    std::copy(HDR10_metadata, HDR10_metadata + 6, out.begin());
    return out;
}

namespace
{
// A file opened only to be looked at, quietly, for as long as this lives: the lines of the look and the marks it
// leaves (sLastMsg, V3_flags, the HDR10 values) are of no concern to the job, which reads the file itself and says what
// it has to then. traceWarnings::silent keeps a warning given once a file for that read.
struct QuietLook
{
    struct NullBuffer final : std::streambuf
    {
        int overflow(const int c) override { return traits_type::not_eof(c); }
    } null;
    std::streambuf* out = std::cout.rdbuf(&null);
    std::streambuf* err = std::cerr.rdbuf(&null);
    const bool lastMsg = sLastMsg;
    const int flags = V3_flags;
    const std::array<unsigned, 6> hdr10 = keptHdr10();
    const bool wasSilent = traceWarnings::silent;
    QuietLook() { traceWarnings::silent = true; }
    QuietLook(const QuietLook&) = delete;
    QuietLook& operator=(const QuietLook&) = delete;
    ~QuietLook()
    {
        std::cout.rdbuf(out);
        std::cerr.rdbuf(err);
        sLastMsg = lastMsg;
        V3_flags = flags;
        std::copy(hdr10.begin(), hdr10.end(), HDR10_metadata);
        traceWarnings::silent = wasSilent;
    }
};
}  // namespace

// What one track of a container may hold waiting to be muxed. It was 192 MiB, below the 256 MiB a video reader takes a
// picture up to (MAX_TMP_BUFFER_SIZE): a 250 MiB picture from Matroska was refused here, with a message about
// the frame rate. The room above 256 MiB is for the data of the track that follows such a picture.
static constexpr int MAX_DEMUX_BUFFER_SIZE = 1024 * 1024 * (256 + 16);
// The least a reader gets of a track as its first block, where the track has more. The listing and the reader of a
// track tell sound packed in an LPCM track by this much of its start (BurstUnpacker::LPCM_FIRST): the two are one
// number, or they could tell differently.
static constexpr int MIN_READED_BLOCK = 16384;
static_assert(MIN_READED_BLOCK == BurstUnpacker::LPCM_FIRST,
              "the first block of a track and BurstUnpacker::LPCM_FIRST");

// ** THE FILE NAME DECIDES WHICH READER OPENS A FILE, AND A NAME CAN BE WRONG. **
//
// A broadcast capture called .mpg is very often a transport stream, and it was then handed to the
// program stream reader. What came back was either an error phrased in that reader's own terms, or
// for several combinations nothing at all: a banner, one blank line and exit 0, which reads as
// "there is nothing in this file".
//
// Measured by copying one real file of each kind under every extension in turn. Every container is
// chosen from the name this way, not only .mpg.
//
// So the name is checked against the first bytes. The rule is deliberately one sided: a file is
// refused only when the content positively identifies a DIFFERENT container. When the content
// cannot be identified, nothing is said and the old path runs, so an elementary stream, a format
// without a signature and anything unusual are all left exactly as they were.
static bool syncsAt(const uint8_t* buf, const int len, const int stride, const int offset)
{
    int seen = 0;
    for (int i = offset; i < len; i += stride)
    {
        if (buf[i] != 0x47)
            return false;
        if (++seen >= 16)
            return true;
    }
    return false;
}

// Whether a run of 16 transport stream packets of 188, 192 or 204 bytes begins anywhere in the first `limit` bytes of
// a file: a stream that begins after some rubbish has one, a file encrypted as a whole has none
static bool packetRunWithin(const std::string& fileName, const int64_t limit)
{
    File file;
    if (!file.open(fileName.c_str(), File::ofRead))
        return true;  // whatever opens it next reports that
    constexpr int chunk = 1 << 20;
    constexpr int tail = 204 * 16;  // a run that starts near the end of a chunk is checked in the next one
    std::vector<uint8_t> buf(chunk + tail);
    int have = 0;
    for (int64_t read = 0; read < limit;)
    {
        const int got = file.read(buf.data() + have, chunk);
        if (got <= 0)
            break;
        read += got;
        have += got;
        const int last = have < tail ? 0 : have - tail;
        for (int i = 0; i < (got < chunk ? have : last); ++i)
            if (buf[i] == 0x47)
                for (const int stride : {188, 192, 204})
                {
                    int n = 0;
                    while (n < 16 && i + n * stride < have && buf[i + n * stride] == 0x47) ++n;
                    if (n == 16)
                        return true;
                }
        // A whole file of fewer than 16 packets has no run of 16: it is one where each of its packets begins with the
        // sync byte (a test pattern of one to three packets was said to hold no transport stream, as if encrypted)
        if (got < chunk && read == have)
            for (const int stride : {188, 192, 204})
            {
                const int sync = stride == 192 ? 4 : 0;  // a 192 byte packet begins with 4 bytes of time
                bool all = have > 0 && have < 16 * stride && have % stride == 0;
                for (int i = sync; all && i < have; i += stride) all = buf[i] == 0x47;
                if (all)
                    return true;
            }
        // keep the tail, where a run can begin that the next chunk completes
        std::memmove(buf.data(), buf.data() + last, static_cast<size_t>(have - last));
        have -= last;
    }
    return false;
}

// The families the name can put a file into. ctUnknown means the name says nothing useful, which
// includes every elementary stream.
enum class NamedAs
{
    ctUnknown,
    ctTS,
    ctPS,
    ctMP4,
    ctMKV,
    ctElementary
};

static NamedAs familyOfExt(const std::string& ext)
{
    if (ext == "ts" || ext == "m2ts" || ext == "mts" || ext == "m2t" || ext == "ssif")
        return NamedAs::ctTS;
    if (ext == "mpg" || ext == "mpeg" || ext == "vob" || ext == "evo")
        return NamedAs::ctPS;
    if (ext == "mp4" || ext == "mov" || ext == "m4v" || ext == "m4a")
        return NamedAs::ctMP4;
    // WebM is Matroska with a narrower set of codecs, and .mk3d is the name used for 3D Matroska files.
    // an ASS or SSA script, an Ogg file and a WavPack file are read as the Matroska file of their tracks (assFile.h,
    // oggFile.h, wavpackFile.h)
    if (ext == "mkv" || ext == "mka" || ext == "mks" || ext == "mk3d" || ext == "webm" || ext == "ass" ||
        ext == "ssa" || ext == "ogg" || ext == "oga" || ext == "opus" || ext == "wv")
        return NamedAs::ctMKV;
    // The only elementary extensions the dispatch acts on. Every other unknown extension already
    // reaches the reader that works the codec out from the bytes, so naming one would gain nothing.
    if (ext == "264" || ext == "h264" || ext == "mvc")
        return NamedAs::ctElementary;
    return NamedAs::ctUnknown;
}

// Within the transport family the two shapes are not interchangeable, and only one direction
// sorts itself out. A file of 192 byte packets named .ts is detected by TSDemuxer::checkForRealM2ts,
// which says so and carries on. The other way round there is no such check, because that one only
// ever turns the mode on, so a file of plain 188 byte packets named .m2ts reached the reader as
// though it carried timestamps and came back as "Invalid tsPacket->getHeaderSize".
//
// Making the reader symmetrical would change how every .m2ts file is opened, which is a large
// blast radius for a small gain, so the mismatch is named here instead.
static bool namedAsM2ts(const std::string& ext) { return ext == "m2ts" || ext == "mts" || ext == "ssif"; }

// What the help has always asked of lang=: exactly three letters, in either case. Which three is not checked, so a
// code that worked before still works.
static bool isLangCodeForMeta(const std::string& value)
{
    if (value.size() != 3)
        return false;
    for (const char c : value)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')))
            return false;
    return true;
}

// A well formed BCP 47 language tag (RFC 5646, 2.1) that starts with a language of two or three letters: the language,
// up to three extended languages, then a script, a region, variants, extensions and a private part, each in its
// place. "de", "pt-BR", "zh-Hant-TW", "sr-Latn-RS" and "de-CH-1996" are; "german", "en_US" and "x-klingon" are not.
static bool isBcp47Tag(const std::string& value)
{
    std::vector<std::string> parts;
    size_t start = 0;
    while (true)
    {
        const size_t dash = value.find('-', start);
        parts.push_back(value.substr(start, dash == std::string::npos ? std::string::npos : dash - start));
        if (dash == std::string::npos)
            break;
        start = dash + 1;
    }
    const auto all = [](const std::string& s, auto test)
    {
        if (s.empty())
            return false;
        for (const char c : s)
            if (!test(static_cast<unsigned char>(c)))
                return false;
        return true;
    };
    const auto alpha = [&](const std::string& s) { return all(s, [](unsigned char c) { return isalpha(c) != 0; }); };
    const auto digit = [&](const std::string& s) { return all(s, [](unsigned char c) { return isdigit(c) != 0; }); };
    const auto alnum = [&](const std::string& s) { return all(s, [](unsigned char c) { return isalnum(c) != 0; }); };

    size_t i = 0;
    if (!(alpha(parts[0]) && (parts[0].size() == 2 || parts[0].size() == 3)))
        return false;
    ++i;
    for (int ext = 0; ext < 3 && i < parts.size() && parts[i].size() == 3 && alpha(parts[i]); ++ext) ++i;  // extlang
    if (i < parts.size() && parts[i].size() == 4 && alpha(parts[i]))
        ++i;  // script
    if (i < parts.size() && ((parts[i].size() == 2 && alpha(parts[i])) || (parts[i].size() == 3 && digit(parts[i]))))
        ++i;  // region
    while (i < parts.size() && alnum(parts[i]) &&
           ((parts[i].size() >= 5 && parts[i].size() <= 8) ||
            (parts[i].size() == 4 && isdigit(static_cast<unsigned char>(parts[i][0])) != 0)))
        ++i;  // variants
    while (i < parts.size() && parts[i].size() == 1 && alnum(parts[i]) && tolower(parts[i][0]) != 'x')
    {
        // an extension: its singleton, then one or more parts of 2 to 8
        ++i;
        const size_t first = i;
        while (i < parts.size() && parts[i].size() >= 2 && parts[i].size() <= 8 && alnum(parts[i])) ++i;
        if (i == first)
            return false;
    }
    if (i < parts.size() && parts[i].size() == 1 && tolower(parts[i][0]) == 'x')
    {
        ++i;
        const size_t first = i;
        while (i < parts.size() && !parts[i].empty() && parts[i].size() <= 8 && alnum(parts[i])) ++i;
        if (i == first)
            return false;
    }
    return i == parts.size();
}

// packet: the length of the packets of a transport stream (188, 192 or 204)
static NamedAs familyOfContent(const uint8_t* buf, const int len, const char** name, bool* isM2ts, int* packet)
{
    if (len >= 192 * 17)
    {
        if (syncsAt(buf, len, 188, 0))
        {
            *name = "a transport stream of plain 188 byte packets, so rename it to .ts";
            *isM2ts = false;
            *packet = 188;
            return NamedAs::ctTS;
        }
        if (syncsAt(buf, len, 192, 4))
        {
            *name = "a transport stream with arrival timestamps, so rename it to .m2ts";
            *isM2ts = true;
            *packet = 192;
            return NamedAs::ctTS;
        }
        // ** A TRANSPORT STREAM IS KNOWN BY ITS PACKETS FROM ANY BYTE, ALSO OF 204 BYTES. ** Only packets of 188 bytes
        // from the first byte and of 192 bytes from the fifth were known here. A file of 204-byte packets, or a
        // recording cut inside a packet, named .m2ts was read on the 192-byte grid of its name, and no track of it
        // could be read; named .mpg it went to the program stream reader ("Invalid copyLen"), and without an extension
        // it was "Can't detect stream type". The grid is now looked for from any of the first bytes of a packet, as
        // the transport stream reader does (TSDemuxer::checkForRealM2ts), and such a file is read as a .ts, whose
        // reader finds its grid; a cut of 192-byte packets as an .m2ts.
        for (const int stride : {188, 192, 204})
            for (int first = 0; first < stride; ++first)
                if (syncsAt(buf, len, stride, first))
                {
                    *name = stride == 192   ? "a transport stream with arrival timestamps, so rename it to .m2ts"
                            : stride == 188 ? "a transport stream of plain 188 byte packets, so rename it to .ts"
                                            : "a transport stream of 204 byte packets, so rename it to .ts";
                    *isM2ts = stride == 192;
                    *packet = stride;
                    return NamedAs::ctTS;
                }
    }
    if (len >= 16)
    {
        // A pack header. An H.264 stream cannot begin this way: 0xBA sets the bit that H.264
        // requires to be zero in the byte after a start code.
        if (buf[0] == 0 && buf[1] == 0 && buf[2] == 1 && buf[3] == 0xBA)
        {
            *name = "an MPEG program stream, so rename it to .mpg";
            return NamedAs::ctPS;
        }
        if (buf[0] == 0x1A && buf[1] == 0x45 && buf[2] == 0xDF && buf[3] == 0xA3)
        {
            *name = "a Matroska file, so rename it to .mkv";
            return NamedAs::ctMKV;
        }
        if (!memcmp(buf + 4, "ftyp", 4))
        {
            *name = "an mp4 or QuickTime file, so rename it to .mp4";
            return NamedAs::ctMP4;
        }
        // A start code, so a raw stream rather than a container. This is tested last on purpose:
        // the length field of the first mp4 box is four bytes and can itself read as 00 00 01 xx,
        // so ftyp has to be ruled out first. A pack header is already handled above, and it is the
        // one start code that does begin a container.
        const bool startCode3 = buf[0] == 0 && buf[1] == 0 && buf[2] == 1;
        const bool startCode4 = buf[0] == 0 && buf[1] == 0 && buf[2] == 0 && buf[3] == 1;
        if (startCode3 || startCode4)
        {
            *name =
                "a raw stream and not a container at all, so give it a name that is not a "
                "container extension, for example .264";
            return NamedAs::ctElementary;
        }
        // Raw AC-3 or DTS under a container's name: AC-3 named .mp4 was read as an mp4 file, "moov atom not found"
        if (buf[0] == 0x0B && buf[1] == 0x77)
        {
            *name = "a raw AC-3 stream and not a container at all, so rename it to .ac3";
            return NamedAs::ctElementary;
        }
        if (buf[0] == 0x7F && buf[1] == 0xFE && buf[2] == 0x80 && buf[3] == 0x01)
        {
            *name = "a raw DTS stream and not a container at all, so rename it to .dts";
            return NamedAs::ctElementary;
        }
    }
    return NamedAs::ctUnknown;
}

// A name without an extension, or with one tsMuxeR does not know, sends the file to the raw stream readers. A transport
// stream or a Matroska file named so was "Can't detect stream type", or read as junk frames: such a name is now told
// when the file is a container. Any other content under such a name is left to the readers, as before.
//
// ** A CONTAINER UNDER ANOTHER NAME IS READ AS WHAT IT IS. ** The name decides which reader opens a file, in many
// places, and a file whose content is another container was refused with the advice to rename it (0894e7ee). Many
// recorders save a transport stream as .mpg, or plain 188 byte packets as .mts or .m2ts, so a recording could not be
// read as it came. Such a file is now given a second name with the extension of what it is (nameAlias.h), which every
// reader then sees, and a note says so. Only a container the content names for certain is read this way (the four
// signatures of familyOfContent); a raw stream under the name of a container is refused as before, as its codec is not
// known from its first bytes. A file that already has the second name is not hidden: the refusal stands then.
// Returns the name to read the file by: its own, or the second one.
static std::string readAsName(const std::string& fileName, const std::string& ext)
{
    if (isVobSubPair(fileName))
        return fileName;  // a .sub file of DVD subtitles is a program stream by its nature
    // ** THE INDEX OF DVD SUBTITLES IS NOT THE SUBTITLES. ** DVD subtitles outside a disc are a pair of files: the
    // pictures in a .sub file, and their times and colours in an .idx file beside it. The .sub file is the one to give;
    // given the .idx file, the answer was "Can't detect stream type", which told nothing (#31 K59). It now says what
    // the file is, and which file to give, or that this one is missing.
    if (strToLowerCase(ext) == "idx")
    {
        File index;
        char start[32] = {};
        if (index.open(fileName.c_str(), File::ofRead) && index.read(start, 19) == 19 &&
            !memcmp(start, "# VobSub index file", 19))
        {
            const std::string stem = fileName.substr(0, fileName.size() - 3);
            const std::string sub = fileExists(stem + "sub") || !fileExists(stem + "SUB") ? stem + "sub" : stem + "SUB";
            if (fileExists(sub))
                THROW(ERR_USAGE, fileName << " is the index of DVD subtitles (VobSub). The subtitles are in the file "
                                          << "beside it: give " << sub << ", and the index is read with it.")
            THROW(ERR_SOURCE, fileName << " is the index of DVD subtitles (VobSub), and the file with the subtitles, "
                                       << sub << ", is not beside it. Nothing can be read from the index alone.")
        }
    }
    const NamedAs named = familyOfExt(ext);

    File file;
    if (!file.open(fileName.c_str(), File::ofRead))
        return fileName;  // let whatever opens it next report that properly
    uint8_t buf[192 * 20];
    const int len = file.read(buf, sizeof(buf));
    file.close();
    if (len <= 0)
        return fileName;

    const char* what = nullptr;
    bool contentIsM2ts = false;
    int packet = 0;
    const NamedAs found = familyOfContent(buf, len, &what, &contentIsM2ts, &packet);
    // ** A FILE NAMED AS A TRANSPORT STREAM THAT HOLDS NONE SAYS SO. ** Some TVs and receivers encrypt a recording as a
    // whole before they store it: not one packet is left in it, and the reader stopped with "Invalid
    // tsPacket->getHeaderSize", which says nothing a user can act on. Where no run of packets of 188, 192 or 204 bytes
    // is in the first 32 MB (a recording can begin with some MB of rubbish before its packets), that is said instead.
    if (found == NamedAs::ctUnknown && named == NamedAs::ctTS && !packetRunWithin(fileName, 32 << 20))
    {
        // ** A BLU-RAY CLIP THAT IS STILL ENCRYPTED IS SAID TO BE SO. ** Its packets past the first of each unit
        // cannot be read either, and such a clip was refused as a recording a TV encrypted, in a mux and in the
        // listing of its playlist. A file with the marks of an encrypted clip is now refused as still encrypted.
        // The first 16 bytes of each unit of 6144 bytes stay clear, so its first packet has its sync byte: asked of
        // the first four units, so that a recording a TV encrypted is not taken for such a clip by chance
        bool clearHeads = namedAsM2ts(strToLowerCase(ext));
        if (File units; clearHeads && units.open(fileName.c_str(), File::ofRead))
            for (int unit = 0; clearHeads && unit < 4; ++unit)
            {
                uint8_t head[5] = {};
                clearHeads = units.seek(static_cast<int64_t>(unit) * 6144, File::SeekMethod::smBegin) != -1 &&
                             units.read(head, 5) == 5 && head[4] == 0x47;
            }
        else
            clearHeads = false;
        if (clearHeads)
            checkEncryptedInput(fileName, true);
        THROW(ERR_SOURCE, "The file " << fileName << " is named ." << ext
                                      << ", but no run of transport stream packets is in its first 32 MB, so it holds "
                                         "no stream tsMuxeR can read. A recording that a TV or a receiver encrypted as "
                                         "a whole looks like this, and only the device that made it can play it.")
    }
    if (found == NamedAs::ctUnknown)
        return fileName;
    if (named == NamedAs::ctUnknown && found == NamedAs::ctElementary)
        return fileName;
    if (found == named)
    {
        // Same family. Only the one direction the reader cannot sort out is worth naming: plain
        // packets under a name that promises timestamps. The reverse is detected further down and
        // already works, so it is left alone.
        if (found != NamedAs::ctTS || contentIsM2ts || !namedAsM2ts(ext))
            return fileName;
    }

    const char* asExt = found == NamedAs::ctTS    ? (contentIsM2ts ? "m2ts" : "ts")
                        : found == NamedAs::ctPS  ? "mpg"
                        : found == NamedAs::ctMP4 ? "mp4"
                        : found == NamedAs::ctMKV ? "mkv"
                                                  : nullptr;
    if (asExt)
    {
        const std::string alias = fileName + "." + asExt;
        if (nameAlias::resolve(alias) == fileName)
            return alias;  // named so before
        if (!fileExists(alias))
        {
            nameAlias::add(alias, fileName);
            const char* kind = found == NamedAs::ctTS
                                   ? (contentIsM2ts   ? "a transport stream with arrival timestamps"
                                      : packet == 204 ? "a transport stream of 204 byte packets"
                                                      : "a transport stream of plain 188 byte packets")
                               : found == NamedAs::ctPS  ? "an MPEG program stream"
                               : found == NamedAs::ctMP4 ? "an mp4 or QuickTime file"
                                                         : "a Matroska file";
            LTRACE(LT_INFO, 2,
                   "The file " << fileName << (ext.empty() ? std::string(" has no extension") : " is named ." + ext)
                               << ", but it is " << kind << ", so it is read as one.");
            return alias;
        }
    }
    if (named == NamedAs::ctUnknown && ext.empty())
        THROW(ERR_SOURCE, "The file " << fileName
                                      << " has no extension, and the name is what decides how it is read, but it is "
                                      << what << " and try again.")
    THROW(ERR_SOURCE, "The file " << fileName << " is named ." << ext
                                  << ", and the name is what decides how it is read, but it is " << what
                                  << " and try again.")
}

// The METADemuxers that exist: a mux job is being made, and the files it reads are looked at for it
// (DetectStreamReader)
static int metaDemuxersOpen = 0;

bool METADemuxer::jobOpen() { return metaDemuxersOpen > 0; }

METADemuxer::METADemuxer(const BufferedReaderManager& readManager)
    : m_containerReader(*this, readManager), m_shiftedSubReader(*this, readManager), m_readManager(readManager)
{
    ++metaDemuxersOpen;
    m_flushDataMode = false;
    m_HevcFound = false;
    m_MvcFound = false;
    m_totalSize = 0;
    m_lastProgressY = 0;
    m_lastReadRez = 0;
}

METADemuxer::~METADemuxer()
{
    --metaDemuxersOpen;
    readClose();
    for (FileListIterator*& m_iterator : m_iterators) delete m_iterator;
}

int64_t METADemuxer::getDemuxedSize()
{
    int64_t rez = 0;
    for (const StreamInfo& si : m_codecInfo)
        rez += si.m_streamReader->getProcessedSize();  // m_codecInfo[i].m_dataProcessed;
    return rez + m_containerReader.getDiscardedSize();
}

void METADemuxer::packetLeftOut(const MediaPacket& packet)
{
    if (auto* srt = dynamic_cast<SRTStreamReader*>(packet.producer); srt != nullptr && packet.payloadSize > 0)
        srt->recordLeftOut(packet);
}

int METADemuxer::readPacket(MediaPacket& avPacket)

{
    avPacket.trackNo = 0;
    avPacket.payload = nullptr;
    avPacket.payloadSize = 0;
    avPacket.addedBytes = 0;
    avPacket.producer = nullptr;
    m_lastReadRez = 0;
    int delayedReadOn = 0;  // how often a held back stream was read on in this call (below)
    while (true)
    {
        int minDtsIndex = -1;
        int64_t minDts = LLONG_MAX;
        bool allDataDelayed = true;
        bool someDelayed = false;  // a stream that held back its read (DATA_DELAYED) and has not ended
        while (allDataDelayed)
        {
            someDelayed = false;
            for (int i = 0; i < static_cast<int>(m_codecInfo.size()); i++)
            {
                StreamInfo& streamInfo = m_codecInfo[i];
                if (!m_flushDataMode)
                {
                    // A negative timeshift: its packets are due this much before their place in the file. 10 s
                    // more, as the time a file has been read to is that of its latest packet, and a transport
                    // stream carries its video well ahead of a subtitle that is due at the same time.
                    if (streamInfo.m_timeShift < 0)
                        if (auto* wrapper = dynamic_cast<ContainerToReaderWrapper*>(streamInfo.m_dataReader))
                            wrapper->setReadAhead(streamInfo.m_readerID,
                                                  m_muxPos - streamInfo.m_timeShift + 10 * INTERNAL_PTS_FREQ);
                    streamInfo.lastReadRez = streamInfo.read();
                    if (streamInfo.lastReadRez == BufferedFileReader::DATA_DELAYED)
                    {
                        someDelayed = true;
                        continue;  // skip stream
                    }
                    allDataDelayed = false;
                    if (streamInfo.lastReadRez == BufferedFileReader::DATA_NOT_READY)
                    {
                        m_lastReadRez = BufferedFileReader::DATA_NOT_READY;
                        return BufferedFileReader::DATA_NOT_READY;
                    }
                    if (streamInfo.lastReadRez != BufferedFileReader::DATA_EOF2)
                    {
                        if (streamInfo.m_lastDTS < minDts)
                        {
                            minDtsIndex = i;
                            minDts = streamInfo.m_lastDTS;
                        }
                    }
                    else if (streamInfo.m_lastDTS < minDts && !streamInfo.m_flushed)
                    {
                        minDtsIndex = i;
                        minDts = streamInfo.m_lastDTS;
                    }
                }
                else
                {
                    allDataDelayed = false;
                    if (streamInfo.m_lastDTS < minDts && !streamInfo.m_flushed)
                    {
                        minDtsIndex = i;
                        minDts = streamInfo.m_lastDTS;
                    }
                }
            }
            if (allDataDelayed)
                for (const StreamInfo& si : m_codecInfo)
                {
                    const auto cReader = dynamic_cast<ContainerToReaderWrapper*>(si.m_dataReader);
                    if (cReader)
                        cReader->resetDelayedMark();
                }
        }
        // ** THE PIECES OF A PACKET STAY TOGETHER. ** A reader hands a packet over MAX_AV_PACKET_SIZE out in pieces
        // with the same times (a PGS segment over 32 KB), and the muxers join them to one PES, or one record of a
        // demux, only while no packet of another track comes between them. A track of a container that had waited
        // for its data (DATA_DELAYED) and got it between two pieces had not been up for its time, and was taken
        // between them where that time was not later than theirs: the segment was split over two PES with the other
        // track's PES between them, the second beginning inside the segment's data, and a demuxed .sup got a second
        // header inside the segment. A stream whose reader says more of its packet follows (morePiecesFollow) is
        // taken first now. Every stream was read above as before: only the choice changes, and a packet held back
        // after a gap (m_held) waits as it did.
        if (!m_flushDataMode)
            for (int i = 0; i < static_cast<int>(m_codecInfo.size()); i++)
            {
                const StreamInfo& si = m_codecInfo[i];
                if (!si.m_held && si.lastReadRez != BufferedFileReader::DATA_DELAYED &&
                    si.lastReadRez != BufferedFileReader::DATA_EOF2 && si.m_streamReader->morePiecesFollow())
                {
                    minDtsIndex = i;
                    minDts = si.m_lastDTS;
                    break;
                }
            }
        if (minDtsIndex != -1)
        {
            m_muxPos = (std::max)(m_muxPos, minDts);
            StreamInfo& chosen = m_codecInfo[minDtsIndex];
            if (chosen.m_held)
            {
                // the packet after a gap of a join, now that the other streams have come up to it (below)
                avPacket = chosen.m_heldPacket;
                chosen.m_held = false;
                chosen.m_lastDTS = avPacket.decodeTime +
                                   (avPacket.codecNumber == CODEC_S_SRT || avPacket.codecNumber == CODEC_S_MKVCOPY
                                        ? 0
                                        : avPacket.shownDuration);
                if (!m_quiet)
                    updateReport(true);
                return 0;
            }
            const int64_t endBefore = chosen.m_lastDTS;
            if (!m_flushDataMode)
            {
                if (m_codecInfo[minDtsIndex].lastReadRez != BufferedFileReader::DATA_EOF2)
                {
                    // ** THE PACKET STARTS AT THIS STREAM'S OWN POSITION. ** A reader that asks for more data
                    // without saying where its stream stands (the PGS, SRT, Matroska copy and video copy readers)
                    // left the packet as the stream before had it: the time of another track, or this one's with
                    // the timeshift added, and the timeshift was added again below. With timeshift=5000ms 57 of 95
                    // subtitles of a disc came up to 10 s after they were due. A reader that does say keeps its
                    // own word; one that does not leaves its stream where it stood.
                    avPacket.payload = nullptr;
                    avPacket.payloadSize = 0;
                    avPacket.shownDuration = 0;
                    avPacket.decodeTime = avPacket.presentTime =
                        m_codecInfo[minDtsIndex].m_lastDTS - m_codecInfo[minDtsIndex].m_timeShift;
                    const int res = m_codecInfo[minDtsIndex].m_streamReader->readPacket(avPacket);
                    m_codecInfo[minDtsIndex].m_lastAVRez = res;
                    // sound after lost data of a TS goes on at its PES time (SimplePacketizerReader::applyPesMark):
                    // its packet waits for the other streams, as after the gap of a join (below). A read that gave no
                    // frame yet (the frame runs into the next block) hands the move on to the packet that does.
                    const int64_t moved = m_codecInfo[minDtsIndex].m_streamReader->takeMarkGap();
                    chosen.m_markGap += moved;
                    // the picture of a transport stream read: the sound set against it goes on at its own time after
                    // whole PES lost with it only where the picture does, and is told how each loss of it ended
                    // (SimplePacketizerReader::notePictureLossEnd)
                    if (auto* video = dynamic_cast<MPEGStreamReader*>(chosen.m_streamReader);
                        video != nullptr && chosen.m_dataReader == &m_containerReader)
                    {
                        int64_t lostTime = -1;
                        int64_t fromCount = 0;
                        int64_t lostCount = 0;
                        std::vector<ClosedAt> closed;
                        std::vector<int64_t> times;
                        const int outcome = video->takeLossOutcome(lostTime, fromCount, lostCount, closed, times);
                        const auto source = m_containerReader.m_demuxers.find(chosen.m_streamName);
                        if (source != m_containerReader.m_demuxers.end() && source->second.m_demuxer != nullptr)
                            for (StreamInfo& other : m_codecInfo)
                                if (auto* sound = dynamic_cast<SimplePacketizerReader*>(other.m_streamReader);
                                    sound != nullptr && &other != &chosen &&
                                    other.m_dataReader == chosen.m_dataReader &&
                                    other.m_streamName == chosen.m_streamName &&
                                    source->second.m_demuxer->pictureTrackOf(other.m_pid) == chosen.m_pid)
                                {
                                    sound->notePictureFollowed();
                                    if (outcome == 0)
                                        continue;
                                    const int64_t origin = source->second.m_demuxer->markOriginOf(other.m_pid);
                                    std::vector<ClosedAt> onSound = closed;
                                    for (ClosedAt& pause : onSound)
                                        if (pause.end != INT64_MIN)
                                            pause.end = origin != -1 ? (pause.end - origin) * 100000 / 9 : INT64_MIN;
                                    sound->notePictureLossEnd(outcome > 0, moved, lostTime, chosen.m_pid, fromCount,
                                                              lostCount, onSound, times);
                                }
                    }
                }
                else
                {
                    // flush single stream
                    // a raw video file read to its end: whether its last picture is whole
                    StreamInfo& ended = m_codecInfo[minDtsIndex];
                    if (auto* video = dynamic_cast<MPEGStreamReader*>(ended.m_streamReader);
                        video && !m_quiet && !ended.m_sourceFiles.empty() &&
                        video->getSrcContainerType() == AbstractStreamReader::ContainerType::ctNone)
                        video->checkFileEnd(ended.m_sourceFiles.back());
                    m_codecInfo[minDtsIndex].m_streamReader->flushPacket(avPacket);
                    m_codecInfo[minDtsIndex].m_flushed = true;
                }
                // add time shift from external sync source
                // add static time shift
                avPacket.decodeTime += m_codecInfo[minDtsIndex].m_timeShift;
                avPacket.presentTime += m_codecInfo[minDtsIndex].m_timeShift;
                // A text subtitle's duration is how long it stays on screen, not how long until the
                // next one, which can start sooner and even overlap it. Timed by its end, an overlapping
                // subtitle was read after the other tracks had passed its start.
                m_codecInfo[minDtsIndex].m_lastDTS =
                    avPacket.decodeTime +
                    (avPacket.codecNumber == CODEC_S_SRT || avPacket.codecNumber == CODEC_S_MKVCOPY
                         ? 0
                         : avPacket.shownDuration);
                // ** THE SOUND AFTER THE GAP OF A JOIN WAITS FOR ITS TIME. ** A stream is chosen by where its last
                // packet ends, and where a join put a gap in its times (takeTimeGaps), its next packet comes the gap
                // later than that. It was handed on at once, ahead of the video before it, and a transport stream
                // takes its clock from each packet's time: the clock went on by the gap in PCR-only packets, and the
                // pictures of the next file arrived after their decoding times. An MPEG-2 TS joined with itself,
                // whose sound starts 0.48 s after its picture: five PCR-only packets took the clock 0.43 s on, and
                // 3 pictures came up to 71 ms late; three MP4 parts whose AAC is shorter than their picture: one
                // picture 9.8 ms late at each joint. That packet is now held back until the other streams have come
                // up to its time; the gap itself, which keeps the sound of each file against its picture, stays.
                // before the stream's first data the gap is measured from the stream's own start (a gap at the start
                // of a cut part's sound): a first read that asked for more data set its time to the gap already
                const bool firstData = !chosen.m_dataOut;
                if (avPacket.payloadSize > 0)
                    chosen.m_dataOut = true;
                // the same for the packet after a move of the clock by PES marks, which needs no measure
                const bool afterMark = chosen.m_markGap > 0 && !chosen.m_flushed && avPacket.payloadSize > 0;
                if (afterMark)
                    chosen.m_markGap = 0;
                // (the gap of a join belongs to a later packet than the one after a move)
                const bool afterJoinGap =
                    !afterMark && !chosen.m_joinGaps.empty() && !chosen.m_flushed && avPacket.payloadSize > 0 &&
                    avPacket.decodeTime - (firstData ? chosen.m_timeShift : endBefore) >= chosen.m_joinGaps.front() / 2;
                if (afterJoinGap || afterMark)
                {
                    if (afterJoinGap)
                        chosen.m_joinGaps.erase(chosen.m_joinGaps.begin());
                    bool othersBehind = false;
                    for (int i = 0; i < static_cast<int>(m_codecInfo.size()); i++)
                        if (i != minDtsIndex && !m_codecInfo[i].m_flushed &&
                            m_codecInfo[i].lastReadRez != BufferedFileReader::DATA_EOF2 &&
                            m_codecInfo[i].m_lastDTS < avPacket.decodeTime)
                            othersBehind = true;
                    if (othersBehind)
                    {
                        chosen.m_heldPacket = avPacket;
                        chosen.m_held = true;
                        chosen.m_lastDTS = avPacket.decodeTime;
                        continue;
                    }
                }
            }
            else
            {  // flush all streams
                m_codecInfo[minDtsIndex].m_streamReader->flushPacket(avPacket);
                m_codecInfo[minDtsIndex].m_flushed = true;
            }
            if (!m_quiet)
                updateReport(true);
            return 0;
        }
        // ** A STREAM THAT HELD BACK IS READ ON TO ITS END. ** A reader that runs ahead of the mux holds back its next
        // read (DATA_DELAYED) until the other streams come up to it. Where every other stream had ended, as the
        // picture and the sound of a join that ends before the subtitles of a line that plays more of the disc, no
        // stream was left to read and the mux ended there: the rest of that reader was not read, and the job stopped
        // with "The mux stopped before the source was finished". Such a reader is read on (up to 4096 times in a
        // call, so a reader that never gives anything cannot hold the mux), and the mux ends where it gives nothing.
        if (!m_flushDataMode && someDelayed && delayedReadOn < 4096)
        {
            ++delayedReadOn;
            for (const StreamInfo& si : m_codecInfo)
                if (const auto cReader = dynamic_cast<ContainerToReaderWrapper*>(si.m_dataReader))
                    cReader->resetDelayedMark();
            continue;
        }
        if (!m_flushDataMode)
            m_flushDataMode = true;
        else
        {
            if (!m_quiet)
                updateReport(false);
            m_lastReadRez = BufferedFileReader::DATA_EOF;
            return BufferedReader::DATA_EOF;
        }
    }
}

void METADemuxer::openFile(const string& streamName)
{
    m_streamName = streamName;
    readClose();

    TextFile file(m_streamName.c_str(), File::ofRead);
    string str;

    // A track folded into a TrueHD track by merge-ac3-track must not ALSO be muxed as a stream of
    // its own. That combination opened the same track of the same file twice on one container and
    // then crashed while closing, AFTER printing "Mux successful complete", leaving a file that
    // looked finished. It is also meaningless: the compatibility core would be written twice, once
    // braided into the TrueHD track and once beside it.
    //
    // It matters because it is what the interface produces if you set the merge and leave the AC-3
    // track ticked in the track list, which is the natural thing to do.
    //
    // Checked as the lines are read, against what has been read SO FAR, in both directions, so it
    // is caught whichever order the two lines appear in. It has to refuse BEFORE the second of the
    // two streams is opened: refusing afterwards would leave the duplicate open and the close would
    // still be the one that crashes.
    std::set<std::pair<string, int>> muxedTracks;
    std::set<std::pair<string, int>> mergeSources;

    file.readLine(str);
    while (str.length() > 0)
    {
#ifdef _WIN32
        // ** A META FILE IN THE CODE PAGE OF THE SYSTEM IS READ IN IT. ** Older versions of the window saved the meta
        // file in the code page of the system (QString::toLocal8Bit), and so does an editor that saves in it. Its
        // names were taken as UTF-8: the files opened (toWide takes such a name by the code page), but the mux
        // ended with "No mapping for the Unicode character exists in the target multi-byte code page." where a path
        // was made of a name, and what was printed of it showed signs in place of its letters. A line that is not
        // UTF-8 is read in the code page of the system, as the name is opened, and goes on as UTF-8; a UTF-8 line
        // stays as it is. By field (utf8OfMetaLine).
        str = utf8OfMetaLine(str);
#endif
        // A tab outside quotes is a space, as on the MUXOPT line: a tab between the fields of a track line, or a
        // line holding only a tab, stopped the job
        bool quoted = false;
        for (char& c : str)
        {
            if (c == '"')
                quoted = !quoted;
            else if (c == '\t' && !quoted)
                c = ' ';
        }
        str = trimStr(str);
        if (str.length() == 0 || str[0] == '#')
        {
            file.readLine(str);
            continue;
        }
        // A MUXOPT line indented with a tab and then spaces was taken for a track line and stopped the job
        if (strStartWith(str.substr((std::min)(str.find_first_not_of(" \t"), str.size())), "MUXOPT"))
        {
            file.readLine(str);
            continue;
        }
        // A quote that is not closed, such as one inside a track-name, cut the line there: the rest was read as
        // parameters no track has, with a warning for each, and the name was lost
        if (std::count(str.begin(), str.end(), '"') % 2 != 0)
            THROW(ERR_USAGE, "A quote on this meta line is not closed, so it cannot be read: "
                                 << trimStr(str)
                                 << ". A file name or a value with a comma in it goes in quotes; a value cannot hold "
                                    "a quote itself.")
        vector<string> params = splitQuotedStr(str.c_str(), ',');
        if (params.size() < 2)
            THROW(ERR_INVALID_CODEC_FORMAT, "Invalid codec format: " << str)
        map<string, string> addParams;
        for (unsigned i = 2; i < params.size(); i++)
        {
            // params[i] = strToLowerCase ( params[i] );
            // The value is everything after the first '=': a track-name with an '=' in it was cut there.
            const size_t eq = params[i].find('=');
            const string paramName = trimStr(params[i].substr(0, eq));
            const string paramValue = trimStr(eq == string::npos ? "" : params[i].substr(eq + 1));
            // A parameter given twice, such as lang=eng and lang=ger, took the last value without a word
            if (const auto twice = addParams.find(paramName); twice != addParams.end() && !paramName.empty())
                LTRACE(LT_WARN, 2,
                       "Warning: " << paramName << " is given twice on the line of " << trimStr(params[1]) << " ("
                                   << (twice->second.empty() ? paramName : paramName + "=" + twice->second) << " and "
                                   << (paramValue.empty() ? paramName : paramName + "=" + paramValue)
                                   << "). The last one is used; remove the other.");
            addParams[paramName] = paramValue;
            // Digits alone, or digits and a unit, with no name: the part after a decimal comma, as the parameters are
            // parted at commas. fps=23,976 became fps=23, and timeshift=1,5s timeshift=1 (1 ms), with only a warning
            // about "976" or "5s".
            // Every unit a time takes, and a space before it: timeshift=1,500us and timeshift=1,5 s were read as 1 ms.
            const size_t digitsEnd = paramName.find_first_not_of("0123456789");
            const std::string unit =
                digitsEnd == string::npos ? std::string() : strToLowerCase(trimStr(paramName.substr(digitsEnd)));
            if (eq == string::npos && i > 0 && !paramName.empty() && digitsEnd != 0 &&
                (digitsEnd == string::npos || unit == "ns" || unit == "us" || unit == "ms" || unit == "s" ||
                 unit == "min" || unit == "h"))
                THROW(ERR_USAGE, "\"" << trimStr(params[i - 1]) << "," << paramName
                                      << "\" on a track line: a decimal comma parts the value in two, as the "
                                         "parameters are parted at commas. Write it with a point: "
                                      << trimStr(params[i - 1]) << "." << paramName << ".")
            // A track number is digits alone: track=1.5 was read as track 1, and track=-1 as no track, which skipped
            // the check that the track is in the file and made an empty output that said it was successful
            if (paramName == "track" &&
                (addParams[paramName].empty() || addParams[paramName].find_first_not_of("0123456789") != string::npos ||
                 addParams[paramName].size() > 9))
                THROW(ERR_USAGE, "track=" << addParams[paramName]
                                          << " is not a track number. Write the number the listing gives, digits "
                                             "alone, such as track=1 or track=4113.")
            // The Matroska flags took any value that is not a "no" word as a yes: forced=2 and original=bogus set them
            if (paramName == "forced" || paramName == "hearing-impaired" || paramName == "visual-impaired" ||
                paramName == "text-descriptions" || paramName == "original" || paramName == "commentary" ||
                paramName == "enabled")
            {
                const string lower = strToLowerCase(addParams[paramName]);
                if (!lower.empty() && !defaultParamMeansNo(lower) && lower != "1" && lower != "yes" &&
                    lower != "true" && lower != "on")
                    THROW(ERR_USAGE, paramName << "=" << addParams[paramName] << " is not a value of " << paramName
                                               << ". Write " << paramName << " alone (or =1, =yes) to set the flag, or "
                                               << paramName << "=0 (or =no) to clear it.")
            }
            if (paramName == "default" && defaultParamKind(addParams[paramName]) < 0)
                THROW(ERR_USAGE, "default=" << addParams[paramName]
                                            << " is not a value of default. Write all (or yes) for the default track, "
                                               "forced for the forced subtitles only, or none (or no).")
            if (!isKnownTrackParam(paramName))
            {
                // A misspelled parameter used to be accepted in silence and simply do nothing,
                // so "langauge=deu" looked like it had worked. Warn rather than fail: a meta
                // written for a newer build must keep working on an older one, and refusing
                // would break that.
                LTRACE(LT_WARN, 2, "Warning: unknown track parameter \"" << paramName << "\" ignored.");
            }
        }
        string codec = trimStr(params[0]);
        string codecStreamName = trimStr(params[1]);
        // ** A PIPE IS NO SOURCE. ** A pipe or a device named as a source was read by every look taken at the files
        // before the mux (its tracks, the start of the sound, the captions, the clock of a next file): each took data
        // the mux then did not have. A join gave wrong times or no frames, and a pipe alone hung once the looks had
        // taken it all (4.0.0 too). It is refused before anything is read.
        for (const string& part : extractFileList(codecStreamName))
            if (TSDemuxer::isStreamFile(unquoteStr(trimStr(part))))
                THROW(ERR_USAGE, unquoteStr(trimStr(part))
                                     << " is a pipe or a device: tsMuxeR reads a source more than once. Save it to a "
                                        "file first.")
        // title= names a title of a Blu-ray or DVD disc folder or image (discTitles.h, dvdTitles.h): the line reads the
        // title's playlist, or the cells of the DVD title, whose audio takes its language from the disc. dvd-title=
        // names a DVD title by the disc's own number, as the window writes it: that stays the same whatever the
        // listing of titles makes of the disc.
        auto title = addParams.find("title");
        const bool byDiscNumber = title == addParams.end() && addParams.count("dvd-title");
        if (byDiscNumber)
            title = addParams.find("dvd-title");
        else if (title != addParams.end() && addParams.count("dvd-title"))
            THROW(ERR_USAGE, "title= and dvd-title= both name a title on one line: give one of them.")
        if (title != addParams.end())
        {
            const string disc = unquoteStr(codecStreamName);
            try
            {
                const string videoTs = blurayDiscRoot(disc).empty() ? dvdVideoTs(disc) : string();
                if (byDiscNumber && videoTs.empty())
                    throw UsageError("dvd-title= names a title of a DVD, and " + disc +
                                     " is no DVD folder or image: use title= for a Blu-ray");
                if (!videoTs.empty())
                {
                    std::vector<std::pair<int, std::string>> languages;
                    std::vector<double> chapters;
                    // angle= of a DVD title: its cells are read in that angle, and the line is then a join of VOB
                    // parts, which takes no angle=
                    int angle = 1;
                    if (const auto a = addParams.find("angle"); a != addParams.end())
                    {
                        const string& v = a->second;
                        if (v.empty() || v.size() > 2 || v.find_first_not_of("0123456789") != string::npos ||
                            std::stoi(v) < 1)
                            throw UsageError("angle=" + v + " is no angle: give its number, from 1");
                        angle = std::stoi(v);
                        addParams.erase(a);
                    }
                    int discTitle = 0;
                    codecStreamName = dvdTitleSource(videoTs, title->second, &languages, &chapters, byDiscNumber, 120,
                                                     false, &discTitle, angle);
                    // One angle for a title, as for a playlist (getMplsInfo): the video of one angle and the sound of
                    // another were taken without a word
                    if (const auto [chosen, isNew] =
                            m_dvdTitleAngle.try_emplace(videoTs + "|" + std::to_string(discTitle), angle);
                        !isNew && chosen->second != angle)
                        throw UsageError("The lines of DVD title " + std::to_string(discTitle) + " of " + disc +
                                         " ask for angle " + std::to_string(chosen->second) + " and angle " +
                                         std::to_string(angle) + ": give every line of the title the same angle=");
                    if (m_dvdChapters.empty())
                        for (const double start : chapters)
                            m_dvdChapters.emplace_back(llround(start * 1e9), std::string());
                    LTRACE(LT_INFO, 2,
                           title->first << "=" << title->second << " of " << disc << " is read as " << codecStreamName
                                        << ".");
                    const auto track = addParams.find("track");
                    if (!addParams.count("lang") && track != addParams.end())
                        for (const auto& [id, lang] : languages)
                            if (std::to_string(id) == track->second)
                                if (const string code = iso639FromBcp47(lang); !code.empty())
                                    addParams["lang"] = code;
                }
                else
                {
                    const string playlist = discTitlePlaylist(disc, title->second);
                    LTRACE(LT_INFO, 2,
                           "title=" << title->second << " of " << disc << " is the playlist " << playlist << ".");
                    codecStreamName = "\"" + playlist + "\"";
                }
            }
            catch (const std::exception& e)
            {
                THROW(dynamic_cast<const UsageError*>(&e) ? ERR_USAGE : ERR_SOURCE, e.what() << ".")
            }
            addParams.erase(title);
        }
        codec = strToUpperCase(codec);
        // Only an HEVC reader takes hdr10-override; on another track, such as H.264 on a disc, it did nothing, without
        // a word.
        if (addParams.count("hdr10-override") && codec != "V_MPEGH/ISO/HEVC")
            LTRACE(
                LT_WARN, 2,
                "Warning: hdr10-override applies to HEVC video only, and is ignored for this " << codec << " track.");
        // level= is written into H.264 and HEVC streams only; on VVC, AV1, VP9 or any other track it did nothing,
        // without a word
        if (addParams.count("level") && codec != "V_MPEG4/ISO/AVC" && codec != "V_MPEG4/ISO/MVC" &&
            codec != "V_MPEGH/ISO/HEVC")
            LTRACE(
                LT_WARN, 2,
                "Warning: level= applies to H.264 and HEVC video only, and is ignored for this " << codec << " track.");
        // ** THE KEY IS THE FILE THE LINE OPENS, NOT THE TEXT THAT NAMES IT. **
        //
        // The guard below refuses a track that is both merged into a TrueHD line and muxed on its
        // own, because the two readers then share one DemuxerData and the second close frees what
        // the first still holds. It keyed on the TYPED NAME, and a JOIN is written as "a"+"b", so
        // the joined line and the plain line naming "a" produced different keys and the joined line
        // walked straight past it into the same access violation, after printing "Mux successful
        // complete". Measured on the shipped binary: four separate shapes segfault, of which the
        // smallest is one media file joined to itself.
        //
        // ContainerToReaderWrapper keys its demuxers on fileList[0], not on the typed text, so that
        // is what decides whether two readers share anything. extractFileList is the same splitter
        // addStream itself uses below and the loss report uses in main.cpp: it unquotes, splits an
        // UNQUOTED plus, and leaves a plus INSIDE a quoted path alone, so a file genuinely named
        // with a plus sign is still one file and is still caught when it really is a duplicate.
        const string streamKey = extractFileList(codecStreamName)[0];
        if (codec == "A_MLP" && (addParams.find("merge-ac3-track") != addParams.end() ||
                                 addParams.find("merge-ac3-file") != addParams.end()))
        {
            const bool haveTrack =
                addParams.find("merge-ac3-track") != addParams.end() && !addParams.at("merge-ac3-track").empty();
            const bool haveFile =
                addParams.find("merge-ac3-file") != addParams.end() && !addParams.at("merge-ac3-file").empty();
            if (haveTrack && haveFile)
                THROW(ERR_INVALID_CODEC_FORMAT, "Specify only one of merge-ac3-track or merge-ac3-file.")
            // An empty value reached the merge reader, which stopped with a message of its own inner workings
            if (!haveTrack && !haveFile)
                THROW(ERR_INVALID_CODEC_FORMAT,
                      (addParams.count("merge-ac3-file") ? "merge-ac3-file=" : "merge-ac3-track=")
                          << " has no value on the A_MLP line of " << codecStreamName
                          << ". Give the AC-3 file, such as merge-ac3-file=\"compat.ac3\", or the number of the AC-3 "
                             "track, such as merge-ac3-track=3, or leave the parameter out.")

            if (haveTrack)
            {
                const int thdPid =
                    addParams.find("track") != addParams.end() ? strToInt32(addParams.at("track").c_str()) : 0;
                const int ac3Pid = strToInt32(addParams.at("merge-ac3-track").c_str());
                if (thdPid == 0)
                    THROW(ERR_INVALID_CODEC_FORMAT,
                          "A_MLP with merge-ac3-track requires track=<TrueHD Matroska track number>.")
                if (ac3Pid <= 0)
                    THROW(ERR_INVALID_CODEC_FORMAT, "merge-ac3-track must be a positive Matroska track number.")
                if (ac3Pid == thdPid)
                    THROW(ERR_INVALID_CODEC_FORMAT,
                          "merge-ac3-track must be a different track number than the TrueHD track= parameter.")
                if (muxedTracks.find({streamKey, ac3Pid}) != muxedTracks.end())
                    THROW(ERR_INVALID_CODEC_FORMAT,
                          "Track "
                              << ac3Pid
                              << " is already muxed as a track of its own, so it cannot also be merged into the TrueHD "
                                 "track with merge-ac3-track. Remove that track from the mux and keep only the TrueHD "
                                 "line: merge-ac3-track already carries the AC-3 core inside it, which is where a "
                                 "Blu-ray expects it.")
                mergeSources.insert({streamKey, ac3Pid});
            }
        }
        else if (codec != "A_MLP")
        {
            // Only an A_MLP line builds a TrueHD track with a core from two sources; on another line the
            // parameter did nothing, without a word.
            for (const char* name : {"merge-ac3-file", "merge-ac3-track"})
                if (addParams.count(name))
                    LTRACE(LT_WARN, 2,
                           "Warning: " << name << " is used on an A_MLP line only, and is ignored on this " << codec
                                       << " line of " << codecStreamName
                                       << ". To give a TrueHD stream its AC-3 core, name the TrueHD on an A_MLP line.");
        }
        {
            // The same rule seen from the other side, for a plain track line that names a track an
            // earlier line already claimed as its merge source.
            const auto trackParam = addParams.find("track");
            if (trackParam != addParams.end() && !trackParam->second.empty())
            {
                const int pid = strToInt32(trackParam->second.c_str());
                if (mergeSources.find({streamKey, pid}) != mergeSources.end())
                    THROW(ERR_INVALID_CODEC_FORMAT,
                          "Track " << pid
                                   << " is already being merged into a TrueHD track with merge-ac3-track, so it cannot "
                                      "also be muxed as a track of its own. Remove this line: the AC-3 core is carried "
                                      "inside the TrueHD track, which is where a Blu-ray expects it.")
                muxedTracks.insert({streamKey, pid});
            }
        }
        if (!m_HevcFound)
            m_HevcFound = (codec.find("HEVC") == 12);
        if (!m_MvcFound)
            m_MvcFound = codec == "V_MPEG4/ISO/MVC";
        // a line without a file (a meta line of commas) has no first file: it read past the end of an empty list
        // and the program ended (3.1.0 as well), where the checks of the line (addStream) name the fault
        if (codec == "V_MPEG4/ISO/MVC" && m_mvcSource.empty())
            if (const vector<string> parts = splitQuotedStr(codecStreamName.c_str(), '+'); !parts.empty())
                m_mvcSource = unquoteStr(trimStr(parts[0]));
        if (!convertLine(codec, codecStreamName, addParams) && !addDvLayers(codec, codecStreamName, addParams))
            addStream(codec, codecStreamName, addParams);
        file.readLine(str);
    }

    // a PGS track of the file the video comes from is told so (PGSStreamReader::setVideoOfItsFile, #60)
    for (auto& sub : m_codecInfo)
    {
        auto* pgs = dynamic_cast<PGSStreamReader*>(sub.m_streamReader);
        if (!pgs || sub.m_sourceFiles.empty())
            continue;
        // the files as they are, of a track read under a second name as well (addStream), and however their names are
        // written: the same file named one way on the video line and another way on the subtitle line (./ or ..,
        // other capitals on Windows) was taken for another file, and its track was converted
        const auto realFiles = [](std::vector<std::string> names)
        {
            for (auto& name : names)
            {
                name = nameAlias::resolve(name);
                std::error_code ec;
                const std::filesystem::path p = pathOfName(name);
                const std::filesystem::path c = std::filesystem::weakly_canonical(p, ec);
                if (!ec)
                    name = textOfPath(c, true);
#ifdef _WIN32
                name = strToLowerCase(name);
#endif
            }
            return names;
        };
        for (const auto& video : m_codecInfo)
        {
            if (video.m_codec.empty() || video.m_codec[0] != 'V' ||
                realFiles(video.m_sourceFiles) != realFiles(sub.m_sourceFiles))
                continue;
            const auto* reader = dynamic_cast<const MPEGStreamReader*>(video.m_streamReader);
            pgs->setVideoOfItsFile(
                [reader](double& stream, double& mux)
                {
                    stream = reader ? reader->speedChangedFrom() : 0.0;
                    mux = reader ? reader->getFPS() : 0.0;
                });
            break;
        }
    }

    // A default= the user wrote on a subtitle line wins over one taken from a file name: a disc has one default
    // subtitle, the first that has one, so an earlier file named "forced" took it from a later line that said
    // default=all. The forced file keeps its forced mark for a Matroska output.
    bool defaultWritten = false;
    for (const auto& si : m_codecInfo)
        if (!si.m_codec.empty() && si.m_codec[0] == 'S' && si.m_addParams.count("default") &&
            !si.m_addParams.count("defaultfromname"))
            defaultWritten = true;
    for (auto& si : m_codecInfo)
    {
        if (!si.m_addParams.count("defaultfromname"))
            continue;
        si.m_addParams.erase("defaultfromname");
        if (defaultWritten)
        {
            si.m_addParams.erase("default");
            si.m_addParams.try_emplace("forced", "");
        }
    }

    auto primarySEI = H264StreamReader::SeiMethod::SEI_NotDefined;
    for (const auto& si : m_codecInfo)
    {
        const auto reader = dynamic_cast<H264StreamReader*>(si.m_streamReader);
        if (reader && !reader->isSubStream())
        {
            primarySEI = reader->getInsertSEI();
            break;
        }
    }

    if (primarySEI != H264StreamReader::SeiMethod::SEI_NotDefined)
    {
        bool warned = false;
        for (const auto& i : m_codecInfo)
        {
            const auto reader = dynamic_cast<H264StreamReader*>(i.m_streamReader);
            if (reader && reader->isSubStream())
            {
                if (!warned && reader->getInsertSEI() != primarySEI)
                {
                    LTRACE(LT_INFO, 2,
                           "Parameter 'insertSEI' for MVC dependent view differs from same param for AVC base view. "
                           "Ignore and apply same value");
                    warned = true;
                }
                reader->setInsertSEI(primarySEI);
            }
        }
    }
    placeJoinedSubtitles();
    checkSubtitlePlanes();
}

// ** A 3D PLANE IS ONE OF THE MVC VIDEO. ** The planes of a 3D disc are the offset sequences the MVC video carries, as
// many as its listing gives as 3d-pg-planes. A 3d-plane= past the last of them named a plane no player has, and the
// disc was written without a word. Read from the start of the MVC source, as the listing reads it; a source that does
// not say (or a playlist) is not checked.
void METADemuxer::checkSubtitlePlanes() const
{
    if (m_mvcSource.empty())
        return;
    const string ext = strToLowerCase(extractFileExt(m_mvcSource));
    if (ext == "mpls" || ext == "mpl")
        return;
    bool asked = false;
    for (const StreamInfo& si : m_codecInfo)
        if (si.m_addParams.count("3d-plane") && parse3dPlane(si.m_addParams.at("3d-plane")) != 0xff)
            asked = true;
    if (!asked)
        return;
    int planes = -1;
    for (const CheckStreamRez& s : DetectStreamReader(m_readManager, m_mvcSource, false).streams)
        if (const size_t at = s.streamDescr.find("3d-pg-planes: "); at != string::npos)
        {
            planes = strToInt32(s.streamDescr.substr(at + 14).c_str());
            break;
        }
    if (planes < 0)
        return;
    for (const StreamInfo& si : m_codecInfo)
    {
        const auto it = si.m_addParams.find("3d-plane");
        if (it == si.m_addParams.end())
            continue;
        const uint8_t plane = parse3dPlane(it->second);
        // A video without planes was said to have "0 planes, 0 to -1" (#58)
        if (plane != 0xff && plane >= planes && planes == 0)
            THROW(ERR_USAGE, "3d-plane=" << it->second << " on the line of " << unquoteStr(si.m_streamName)
                                         << " is not a plane of the MVC video, which has no planes. Give "
                                            "3d-plane=255 for none.")
        if (plane != 0xff && plane >= planes)
            THROW(ERR_USAGE, "3d-plane=" << it->second << " on the line of " << unquoteStr(si.m_streamName)
                                         << " is not a plane of the MVC video, which has " << planes
                                         << (planes == 1 ? " plane, 0" : " planes, 0 to " + int32ToStr(planes - 1))
                                         << ". Give one of them, or 3d-plane=255 for none.")
    }
}

// ** THE SUBTITLE FILES OF A JOIN FOLLOW ITS VIDEO. ** A join of .srt or .sup files ("a.srt"+"b.srt") read each file at
// its own times, so the subtitles of every later file came at the start, among those of the first. Each later file
// starts where the video joined from as many files has its file of the same place in the join start: the pictures of
// the files before, as the video reader times them. MP4, MOV and Matroska files say how long their video is. A
// transport stream and an elementary video stream do not, and the subtitles of a later file came at their own times:
// the files before the last are read through for it, a transport stream by the decoding times of its video, as a join
// lays its files (TSDemuxer::fileVideoLengthNs), an elementary stream by its own reader (esVideoLengthNs). A join
// inside a container moves its subtitles itself.
int64_t METADemuxer::esVideoLengthNs(const std::string& codec, const std::map<std::string, std::string>& addParams,
                                     const std::string& fileName)
{
    std::unique_ptr<AbstractStreamReader> reader;
    try
    {
        reader.reset(createCodec(codec, addParams, fileName, true));
    }
    catch (...)
    {
        return -1;
    }
    auto* video = dynamic_cast<MPEGStreamReader*>(reader.get());
    File file;
    if (!video || !file.open(fileName.c_str(), File::ofRead))
        return -1;
    static constexpr uint32_t BLOCK = 2 * 1024 * 1024;
    std::vector<uint8_t> buffer(MAX_AV_PACKET_SIZE + BLOCK);
    int64_t first = INT64_MAX, last = INT64_MIN;
    bool eof = false;
    MediaPacket packet;
    try
    {
        for (;;)
        {
            const int rez = reader->readPacket(packet);
            if (rez == AbstractStreamReader::NEED_MORE_DATA)
            {
                if (eof)
                {
                    // the last picture, which the reader holds until the end of the stream, as the mux flushes it
                    reader->flushPacket(packet);
                    if (packet.payloadSize > 0 && packet.presentTime != TIME_UNSET)
                    {
                        first = (std::min)(first, packet.presentTime);
                        last = (std::max)(last, packet.presentTime);
                    }
                    break;
                }
                const int got = file.read(buffer.data() + MAX_AV_PACKET_SIZE, BLOCK);
                eof = got < static_cast<int>(BLOCK);
                reader->setBuffer(buffer.data(), static_cast<uint32_t>((std::max)(got, 0)), eof);
                continue;
            }
            if (rez != 0)
                break;
            if (packet.payloadSize > 0 && packet.presentTime != TIME_UNSET)
            {
                first = (std::min)(first, packet.presentTime);
                last = (std::max)(last, packet.presentTime);
            }
        }
    }
    catch (...)
    {
        return -1;
    }
    file.close();
    const double fps = video->getFPS();
    if (first > last || fps <= 0)
        return -1;
    // from the first picture shown to the end of the last, one picture after its time
    return static_cast<int64_t>(static_cast<double>(last - first) * 1e9 / INTERNAL_PTS_FREQ + 1e9 / fps + 0.5);
}

// The decoding time of the first composition segment of a .sup file (its time where the file gives none), in 90 kHz
// as in the file; -1 where none is found in its first 64 KiB
static int64_t supFirstCompositionDts(const std::string& fileName)
{
    File file;
    if (!file.open(fileName.c_str(), File::ofRead))
        return -1;
    std::vector<uint8_t> data(64 * 1024);
    const int got = file.read(data.data(), static_cast<uint32_t>(data.size()));
    file.close();
    for (int pos = 0; got > 0 && pos + 13 <= got; pos += 13 + (data[pos + 11] << 8 | data[pos + 12]))
    {
        if (data[pos] != 'P' || data[pos + 1] != 'G')
            return -1;
        const auto at = [&](const int i)
        { return static_cast<int64_t>(data[i]) << 24 | data[i + 1] << 16 | data[i + 2] << 8 | data[i + 3]; };
        if (data[pos + 10] == 0x16)
            return at(pos + 6) != 0 ? at(pos + 6) : at(pos + 2);
    }
    return -1;
}

void METADemuxer::placeJoinedSubtitles()
{
    for (StreamInfo& sub : m_codecInfo)
    {
        auto* srt = dynamic_cast<SRTStreamReader*>(sub.m_streamReader);
        auto* pgs = dynamic_cast<PGSStreamReader*>(sub.m_streamReader);
        const bool copied = dynamic_cast<MatroskaCopyStreamReader*>(sub.m_streamReader) != nullptr;
        if (!srt && !pgs && !copied)
            continue;
        const std::vector<std::string> subFiles = splitQuotedStr(sub.m_fullStreamName.c_str(), '+');
        if (subFiles.size() < 2)
            continue;
        // A join of Matroska files without video (subtitles only, as save-srt or a demux leaves them) is read by a
        // demuxer of its own, which placed each file where the subtitles of the one before end: the second file's
        // subtitles came seconds early. It takes the same starts. A join of MP4 or MOV files without video or sound
        // (WebVTT or tx3g alone) gave every later file its own times, at the start among those of the first: it takes
        // them too. Its text with sound follows the sound of its files. Other containers move their subtitles
        // themselves.
        MatroskaDemuxer* mkvJoin = nullptr;
        MovDemuxer* movJoin = nullptr;
        if (dynamic_cast<ContainerToReaderWrapper*>(sub.m_dataReader))
        {
            const auto it = m_containerReader.m_demuxers.find(sub.m_streamName);
            if (it == m_containerReader.m_demuxers.end())
                continue;
            mkvJoin = dynamic_cast<MatroskaDemuxer*>(it->second.m_demuxer);
            movJoin = dynamic_cast<MovDemuxer*>(it->second.m_demuxer);
            if (mkvJoin && !copied)
            {
                int64_t start = 0, end = 0;
                MatroskaDemuxer first(m_readManager);
                first.openFile(unquoteStr(trimStr(subFiles[0])));
                if (first.getVideoSpanNano(start, end))
                    continue;  // a file with video: the join follows its own video
            }
            else if (movJoin)
            {
                const QuietLook quiet;  // the job reads the file itself, and says what it has to of it then
                MovDemuxer first(m_readManager);
                first.openFile(unquoteStr(trimStr(subFiles[0])));
                if (first.videoLengthNs() > 0 || first.hasSound())
                    continue;  // a file with video or sound: the join follows its own
            }
            else
                continue;
        }
        else if (copied)
            continue;
        bool anyVideo = false;
        bool placed = false;
        for (const StreamInfo& video : m_codecInfo)
        {
            if (video.m_codec.empty() || video.m_codec[0] != 'V')
                continue;
            anyVideo = true;
            const std::vector<std::string> files = splitQuotedStr(video.m_fullStreamName.c_str(), '+');
            if (files.size() != subFiles.size())
                continue;
            std::vector<int64_t> starts{0};
            std::vector<int64_t> firstSets{-1};  // PGSStreamReader::setJoinFirstSets
            int64_t prevEnd = 0;
            int64_t firstLead = -1;  // fileFirstPictureLeadNs of the first file
            for (size_t i = 0; i < files.size(); ++i)
            {
                const std::string file = unquoteStr(trimStr(files[i]));
                const std::string ext = strToUpperCase(extractFileExt(file));
                int64_t start = 0;
                int64_t end = 0;
                bool byLead = false;  // placed by its first picture as it is read alone
                // ** A LATER TS FILE FROM ITS FIRST PICTURE AS IT IS READ ALONE. ** Its subtitles, demuxed from it
                // alone, count from its first picture with parameter sets; the join keeps the pictures before that
                // one, read on from the file before, and lays the files by their decoding times. The subtitles of
                // the second half of a broadcast recording split in two came early by those pictures, 0.8 s. A
                // later file is placed by how far its first picture lies after its first decoding time, against
                // the same of the first file.
                const bool tsFile = ext == "TS" || ext == "M2TS" || ext == "MTS" || ext == "M2T";
                const int ownPid = SubTrackFilter::isSubTrack(video.m_pid) ? video.m_pid >> 16 : video.m_pid;
                if (tsFile && (i == 0 || firstLead != -1))
                {
                    const int64_t lead = TSDemuxer::fileFirstPictureLeadNs(m_readManager, file, i == 0, ownPid);
                    if (i == 0)
                        firstLead = lead;
                    else if (lead != -1)
                    {
                        start = firstLead - lead;
                        byLead = true;
                    }
                }
                if (ext == "MP4" || ext == "MOV" || ext == "M4V")
                {
                    MovDemuxer part(m_readManager);
                    part.openFile(file);
                    end = part.videoLengthNs();
                }
                else if (ext == "MKV" || ext == "MKS" || ext == "MK3D" || ext == "WEBM" || isMemorySourceExt(ext))
                {
                    MatroskaDemuxer part(m_readManager);
                    part.openFile(file);
                    if (!part.getVideoSpanNano(start, end))
                        end = -1;
                }
                else if (i + 1 == files.size())
                    end = 1;  // the last file: where it starts is all that is needed
                else
                {
                    LTRACE(LT_INFO, 2,
                           "Subtitles joined from " << subFiles.size() << " files: reading " << file
                                                    << " for how long its video is.");
                    end = ext == "TS" || ext == "M2TS" || ext == "MTS" || ext == "M2T"
                              ? TSDemuxer::fileVideoLengthNs(
                                    m_readManager, file, i == 0,
                                    SubTrackFilter::isSubTrack(video.m_pid) ? video.m_pid >> 16 : video.m_pid)
                              : esVideoLengthNs(video.m_codec, video.m_addParams, file);
                }
                if (end <= 0)
                {
                    starts.clear();  // a length that cannot be read: the files are placed as before
                    break;
                }
                // (a later TS file is never placed before the one before it: then it goes where its video does)
                if (i > 0)
                {
                    starts.push_back(tsFile && start > prevEnd ? starts.back() + prevEnd
                                                               : starts.back() + prevEnd - start);
                    firstSets.push_back(pgs && byLead && start <= prevEnd
                                            ? supFirstCompositionDts(unquoteStr(trimStr(subFiles[i])))
                                            : -1);
                }
                prevEnd = end;
            }
            if (starts.size() == files.size())
            {
                if (mkvJoin)
                    mkvJoin->setJoinStarts(starts);
                else if (movJoin)
                    movJoin->setJoinStarts(starts);
                else if (srt)
                    srt->setJoinStarts(starts);
                else
                {
                    pgs->setJoinStarts(starts);
                    pgs->setJoinFirstSets(firstSets);
                }
                LTRACE(LT_INFO, 2,
                       "Subtitles joined from " << subFiles.size()
                                                << " files: each file starts where the video file at its place in "
                                                   "the join starts.");
                placed = true;
            }
            break;
        }
        // A join of MP4 or MOV files of text alone that no video file places: each file starts where the text track of
        // the file before it ends (MovDemuxer::accountJoinPart)
        if (movJoin && !placed)
        {
            if (!anyVideo)
                LTRACE(LT_INFO, 2,
                       "Subtitles joined from " << subFiles.size()
                                                << " files: each file starts where the text track of the file before "
                                                   "it ends.");
            else
                LTRACE(LT_WARN, 2,
                       "Warning: subtitles joined from "
                           << subFiles.size()
                           << " files: no video of the job is joined from as many files whose lengths can be read, "
                              "so each file starts where the text track of the file before it ends.");
        }
    }
}

// The folder above the one that holds the playlist is the disc's BDMV folder, and STREAM is in it; for a playlist of
// BACKUP, one more folder up. A bare name means the working directory holds the playlist, so BDMV is one above it.
// The listing and the meta path each had their own copy of this, and both took a playlist named with exactly one
// folder, PLAYLIST/00000.mpls from inside BDMV, for one with no BDMV at all: the listing showed no stream folder and
// the meta path gave every clip an empty name. The meta path also looked for the streams of a BACKUP playlist inside
// BACKUP, where there are none.
//
// The folders are looked at, not only their names: a disc folder whose BDMV folder is itself named BACKUP has its
// STREAM beside that BACKUP's PLAYLIST, and was sent one folder too high. A name relative to the working
// directory says nothing of the folders above it, so ./00000.mpls, a bare name in BACKUP/PLAYLIST
// and PLAYLIST/00000.mpls from inside BACKUP took STREAM from the wrong folder.
std::string METADemuxer::playlistStreamDir(const std::string& mplsFileName)
{
    const char sep = getDirSeparator();
    const string up = string("..") + sep;
    // The folder above a folder path that ends with a separator (an empty path is the working directory), as a path
    // that ends with a separator again; empty for the working directory.
    std::function<string(const string&)> parentOf = [&](const string& d) -> string
    {
        if (d.empty())
            return up;
        const string t = d.substr(0, d.size() - 1);
        const size_t pos = t.find_last_of(sep);
        const string rest = pos == string::npos ? string() : t.substr(0, pos + 1);
        const string last = pos == string::npos ? t : t.substr(pos + 1);
        if (last == ".")
            return parentOf(rest);
        if (last == "..")
            return d + up;
        return rest;
    };
    const auto toPath = [](const string& d)
    {
        const string s = d.empty() ? string(".") : d;
        return pathOfName(s);
    };
    // A folder that holds something: an empty STREAM folder elsewhere is not the disc's
    const auto isFolder = [&](const string& d)
    {
        if (discImage::split(d, nullptr, nullptr))
        {
            std::vector<discImage::Entry> entries;
            return discImage::list(d, &entries) && !entries.empty();
        }
        std::error_code ec;
        return std::filesystem::is_directory(toPath(d), ec) && !std::filesystem::is_empty(toPath(d), ec) && !ec;
    };
    const auto nameOf = [&](const string& d)
    {
        std::error_code ec;
        std::filesystem::path p = std::filesystem::absolute(toPath(d), ec).lexically_normal();
        if (!p.has_filename())
            p = p.parent_path();
        return strToUpperCase(textOfPath(p.filename()));
    };
    const string bdmv = parentOf(toNativeSeparators(extractFileDir(mplsFileName)));
    const string stream = bdmv + "STREAM" + sep;
    if (isFolder(stream))
        return stream;
    if (nameOf(bdmv) == "BACKUP")
        return parentOf(bdmv) + "STREAM" + sep;
    return stream;
}

std::string METADemuxer::mplsTrackToFullName(const std::string& mplsFileName, const std::string& mplsNum)
{
    const string path = playlistStreamDir(mplsFileName);

    const string mplsExt = strToLowerCase(extractFileExt(mplsFileName));
    const string m2tsExt = (mplsExt == "mpls") ? "m2ts" : "mts";

    return clipNameAsOnDisc(path + mplsNum + string("."), m2tsExt);
}

// A camera's card names its clips in capitals, 00000.MTS beside 00000.MPL, and the listing named them so, but the mux
// opened 00000.mts, which a file system that tells case apart (Linux, macOS) does not have. The name is taken in the
// case that exists, lower case first; lower case when neither does, for the message that it cannot be opened.
SubTrackFilter* ContainerToReaderWrapper::pidFilterOf(const std::string& streamName, const int pid) const
{
    const auto it = m_demuxers.find(streamName);
    return it != m_demuxers.end() && it->second.m_demuxer != nullptr ? it->second.m_demuxer->getPidFilter(pid)
                                                                     : nullptr;
}

int METADemuxer::trackOfMadeLayer(const int streamIndex) const
{
    for (const StreamInfo& si : m_codecInfo)
    {
        if (si.m_streamReader == nullptr || si.m_streamReader->getStreamIndex() != streamIndex)
            continue;
        if (si.m_dataReader != &m_containerReader || !SubTrackFilter::isSubTrack(si.m_pid) || (si.m_pid & 0xffff) != 2)
            return -1;
        const SubTrackFilter* filter = m_containerReader.pidFilterOf(si.m_streamName, si.m_pid >> 16);
        if (filter == nullptr || !filter->makesLayer())
            return -1;
        // the track: the first sub track of the same track of the same source
        for (const StreamInfo& other : m_codecInfo)
            if (other.m_streamReader != nullptr && other.m_dataReader == si.m_dataReader &&
                other.m_streamName == si.m_streamName && other.m_pid == ((si.m_pid >> 16) << 16) + 1)
                return other.m_streamReader->getStreamIndex();
        return -1;
    }
    return -1;
}

int METADemuxer::madeLayerOfTrack(const int streamIndex) const
{
    for (const StreamInfo& si : m_codecInfo)
        if (si.m_streamReader != nullptr && si.m_streamReader->getStreamIndex() != streamIndex &&
            trackOfMadeLayer(si.m_streamReader->getStreamIndex()) == streamIndex)
            return si.m_streamReader->getStreamIndex();
    return -1;
}

#ifndef _WIN32
// ** THE FOLDERS OF A DISC IN OTHER LETTERS ARE FOUND TOO. ** A disc copied or mounted with its names in small letters
// (bdmv/stream/00000.m2ts, as some copies and mounts give them) was opened at BDMV/STREAM, which a file system that
// tells capitals apart does not have: its playlist could be neither listed nor muxed ("Can't open file"). Each part of
// the path that does not exist as written is looked for in its folder in any letters. Windows does not tell them apart.
static std::string pathAnyCase(const std::string& path)
{
    if (path.empty() || fileExists(path))
        return path;
    std::string done = path[0] == '/' ? "/" : "";
    size_t from = path[0] == '/' ? 1 : 0;
    while (from <= path.size())
    {
        size_t to = path.find('/', from);
        if (to == std::string::npos)
            to = path.size();
        const std::string part = path.substr(from, to - from);
        std::string next = done + part;
        if (!part.empty() && part != "." && part != ".." && !fileExists(next))
        {
            std::error_code ec;
            const std::string folder = done.empty() ? "." : done;
            bool found = false;
            // stepped without exceptions: a folder that cannot be read leaves the name as written
            for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
            {
                const std::string name = it->path().filename().string();
                if (strToLowerCase(name) == strToLowerCase(part))
                {
                    next = done + name;
                    found = true;
                    break;
                }
            }
            if (!found)
                return path;  // not there in any letters
        }
        done = next + (to < path.size() ? "/" : "");
        from = to + 1;
    }
    return done;
}
#endif

std::string METADemuxer::clipNameAsOnDisc(const std::string& stem, const std::string& lowerExt)
{
    const string lower = stem + lowerExt;
    if (!fileExists(lower))
    {
        const string upper = stem + strToUpperCase(lowerExt);
        if (fileExists(upper))
            return upper;
#ifndef _WIN32
        // one look is enough: the letters of every part, the ending too, are compared in any case
        if (const string onDisc = pathAnyCase(lower); onDisc != lower)
            return onDisc;
#endif
    }
    return lower;
}

std::string METADemuxer::mplsTrackToSSIFName(const std::string& mplsFileName, const std::string& mplsNum)
{
    const string path = playlistStreamDir(mplsFileName) + string("SSIF") + getDirSeparator();

    const string mplsExt = strToLowerCase(extractFileExt(mplsFileName));
    const string ssifExt = mplsExt == "mpls" ? "ssif" : "sif";

    return clipNameAsOnDisc(path + mplsNum + string("."), ssifExt);
}

int METADemuxer::addPGSubStream(const string& codec, const string& _codecStreamName,
                                const map<string, string>& addParams, const MPLSStreamInfo* subStream)
{
    map<string, string> params = addParams;
    params["track"] = int32ToStr(subStream->streamPID);
    if (subStream->type == 2)
        params["subClip"] = "1";
    // An eye of a stereo subtitle or an aligned subtitle is part of the track the line names, not a track of its own:
    // it is not the default track the line may make that one (the disc start selected the left eye, being the first
    // subtitle muxed), and its language is that track's (the caller puts it in lang=). The playlist declares none
    // for it, and it was muxed with none.
    params.erase("default");
    params["srcpgpart"] = "1";
    return addStream(codec, _codecStreamName, params);
}

static double parseFpsValue(const std::string& text);
static void warnSubtitleCanvas(const std::string& what, uint16_t width, uint16_t height, double fps);

// level= as the codec counts it (H.264 in tenths, HEVC in thirtieths), when it is one of the codec's levels; anything
// else is refused with the levels there are.
static int checkedLevel(const std::string& text, const char* codec, const int scale, std::initializer_list<int> levels)
{
    const std::string t = trimStr(text);
    const bool number = !t.empty() && t.find_first_not_of("0123456789.") == std::string::npos &&
                        std::count(t.begin(), t.end(), '.') <= 1 && t.find_first_of("0123456789") != std::string::npos;
    // The value must BE a level: it was rounded first, so 4.15 was taken as 4.2 and 3.95 as 4.0 without a word
    const double scaled = number ? strToDouble(t.c_str()) * scale : -1.0;
    const long idc = number && std::fabs(scaled - std::round(scaled)) < 1e-6 ? lround(scaled) : -1;
    if (std::find(levels.begin(), levels.end(), idc) == levels.end())
    {
        std::string list;
        for (const int l : levels)
            list += (list.empty() ? "" : ", ") +
                    (l % scale ? doubleToStr(static_cast<double>(l) / scale, 1) : std::to_string(l / scale));
        THROW(ERR_USAGE, "level=" << text << " is not a " << codec << " level. The levels are " << list << ".")
    }
    return static_cast<int>(idc);
}

VideoAspectRatio arNameToCode(const string& arName);  // below, with createCodec

// ** A SINGLE LAYER DOLBY VISION TRACK GOES TO A DISC AS TWO LAYERS. ** A UHD Blu-ray player takes Dolby Vision from
// two layers. A track of profile 8, which has the Dolby Vision data inside its one stream, was written to a disc as
// it is, with a warning that it plays as HDR10 only. Its second layer is made now (HevcDolbyVisionFilter): the line
// of the track becomes the two lines a dual layer track is given on, subTrack=1 and subTrack=2. What it needs: a
// Matroska, MP4 or transport stream source, a picture of 3840x2160 whose base is HDR10, the Dolby Vision library
// for the RPUs, and the
// one picture the layer is written with (given with --dv-layer-picture, or made by an ffmpeg the user has). Where one
// of them is missing the track is written as before, and a line says what was missing.
bool METADemuxer::addDvLayers(const string& codec, const string& lineStreamName, const map<string, string>& addParams)
{
    // a disc is written, not a Matroska file whose MUXOPT line still says --blu-ray; a main video of its own line
    if (!m_dvLayerMaking || m_matroskaOutput != 0 || m_demuxOutput || codec != "V_MPEGH/ISO/HEVC" ||
        addParams.count("subTrack") > 0 || addParams.count("subClip") > 0 || addParams.count("secondary") > 0)
        return false;
    if (addParams.count("track") == 0)
    {
        m_dvLayerOtherWay = true;  // a video file without a container
        return false;
    }
    const vector<string> files = splitQuotedStr(lineStreamName.c_str(), '+');
    if (files.size() != 1)
    {
        m_dvLayerOtherWay = true;
        return false;
    }
    const string file = unquoteStr(trimStr(files[0]));
    const string ext = strToLowerCase(extractFileExt(file));
    // the containers whose reader hands a track to the filter that makes the layer
    if (ext != "mkv" && ext != "mk3d" && ext != "mp4" && ext != "m4v" && ext != "mov" && ext != "ts" && ext != "m2ts" &&
        ext != "mts" && ext != "m2t")
    {
        m_dvLayerOtherWay = true;
        return false;
    }
    const int track = strToInt32(addParams.find("track")->second.c_str());
    // The file is looked at here only to tell what the track is. What the look says or sets is of no concern to the
    // job: its lines (a track of the file the job does not take can warn), its errors, and the marks it leaves for
    // the disc (the HDR kind and the size of every video track it probes, V3_flags).
    DetectStreamRez found;
    {
        struct Quiet
        {
            struct NullBuffer final : std::streambuf
            {
                int overflow(const int c) override { return traits_type::not_eof(c); }
            } null;
            std::streambuf* out = std::cout.rdbuf(&null);
            std::streambuf* err = std::cerr.rdbuf(&null);
            const bool lastMsg = sLastMsg;
            const int flags = V3_flags;
            const std::array<unsigned, 6> hdr10 = keptHdr10();
            const bool wasSilent = traceWarnings::silent;
            Quiet() { traceWarnings::silent = true; }
            Quiet(const Quiet&) = delete;
            Quiet& operator=(const Quiet&) = delete;
            ~Quiet()
            {
                std::cout.rdbuf(out);
                std::cerr.rdbuf(err);
                sLastMsg = lastMsg;
                V3_flags = flags;
                std::copy(hdr10.begin(), hdr10.end(), HDR10_metadata);
                traceWarnings::silent = wasSilent;
            }
        } quiet;
        try
        {
            found = DetectStreamReader(m_readManager, file, false);
        }
        catch (...)
        {
            return false;  // the line is read as before, and says what is wrong with the file
        }
    }
    const CheckStreamRez* video = nullptr;
    bool largerVideo = false;  // another HEVC track of the file with a larger picture: this one is its second layer
    for (const CheckStreamRez& stream : found.streams)
        if (stream.trackID == track && stream.codecInfo.programName == codec)
            video = &stream;
    if (video == nullptr || !video->dvSingleLayerHdr10)
        return false;
    for (const CheckStreamRez& stream : found.streams)
        largerVideo |= &stream != video && stream.codecInfo.programName == codec &&
                       stream.streamDescr.find("Resolution: 3840:2160") != string::npos &&
                       video->streamDescr.find("Resolution: 3840:2160") == string::npos;
    if (largerVideo)
        return false;
    const auto note = [&](const string& why)
    {
        m_dvLayerNoted = true;
        LTRACE(LT_WARN, 2,
               "Track " << track << " of " << file
                        << " is single layer Dolby Vision, which a Blu-ray player plays as HDR10 only. Its second "
                           "layer, which would keep Dolby Vision on the disc, is not made: "
                        << why << ".");
        return false;
    };
    if (video->streamDescr.find("Resolution: 3840:2160") == string::npos)
        return note("the picture is not 3840x2160, the size a dual layer disc has");
    if (!DoviLib::instance().available())
        return note(string("the Dolby Vision library (") + DoviLib::libraryName() + ") is needed for it, and " +
                    DoviLib::instance().loadError());
    if (dvLayer::picture().empty())
    {
        double fps = 0;
        if (const auto given = addParams.find("fps"); given != addParams.end())
            fps = strToDouble(given->second.c_str());
        else if (const size_t at = video->streamDescr.find("Frame rate: "); at != string::npos)
            fps = strToDouble(video->streamDescr.c_str() + at + 12);
        if (const string why = dvLayer::make(m_dvLayerFfmpeg, fps); !why.empty())
            return note("the picture it is written with could not be made, as " + why);
    }
    LTRACE(LT_INFO, 2,
           "Track " << track << " of " << file
                    << " is single layer Dolby Vision (profile 8). A Blu-ray player takes Dolby Vision from two "
                       "layers, so its second layer is made: the track is written as a base layer and a second "
                       "layer of 1920x1080 with the Dolby Vision data of each picture.");
    map<string, string> base = addParams;
    base["subTrack"] = "1";
    map<string, string> layer = addParams;
    layer["subTrack"] = "2";
    layer["level"] = "5.1";  // the level the second layer of a disc has, whatever the encoder of the picture chose
    addStream(codec, lineStreamName, base);
    addStream(codec, lineStreamName, layer);
    if (auto* hevc = dynamic_cast<HEVCStreamReader*>(m_codecInfo.back().m_streamReader))
        hevc->quietBeforeSets();  // the pictures it leaves out at its start are said by the track
    return true;
}

// ** SOUND A DISC DOES NOT CARRY IS CONVERTED BY THE USER'S FFMPEG (audioConvert). ** The line of such a track becomes
// the line of the converted file, with the language and the other words of the line; a stereo= adds a second track
// of the same, in stereo. A track the MUXOPT line's choice converts (--convert-audio) is one of a disc output whose
// codec a disc does not carry: AAC, MPEG audio, Opus, Vorbis, FLAC, ALAC, WavPack, and LPCM at a rate a disc does not
// have. A line of a join, of a playlist or of a disc title is not converted: ffmpeg reads one file.
bool METADemuxer::convertLine(const string& codec, const string& lineStreamName, const map<string, string>& addParams)
{
    if (codec.size() < 2 || codec[0] != 'A')
        return false;
    const auto given = addParams.find("convert");
    const auto besideGiven = addParams.find("stereo");
    static const std::set<std::string> NOT_ON_A_DISC = {"A_AAC",  "A_MP3",  "A_OPUS",    "A_VORBIS",
                                                        "A_FLAC", "A_ALAC", "A_WAVPACK4"};
    std::string specText;
    std::string besideText = besideGiven != addParams.end() ? besideGiven->second : std::string();
    bool byDefault = false;
    if (given != addParams.end())
        specText = given->second;
    else if (m_convertDisc && !m_convertDefault.empty() && (NOT_ON_A_DISC.count(codec) > 0 || codec == "A_LPCM"))
        byDefault = true;  // decided below, for LPCM by its rate
    if (specText.empty() && besideText.empty() && !byDefault)
        return false;
    if (strToLowerCase(trimStr(specText)) == "none")
        specText.clear();  // the track stays as it is; a stereo= beside it is still made
    // convert=none with no stereo= is the line as it is: no check, no ffmpeg needed (a join or a playlist with it
    // was refused, and the job needed ffmpeg)
    if (specText.empty() && besideText.empty() && !byDefault)
        return false;

    // ** THE SECOND PASS OVER THE META FILE TAKES WHAT THE FIRST MADE. ** The tracks a converted line became, by the
    // line and the settings: the second pass (the search of the key pictures of a cut) listed the source again and
    // read up to 1 GB of a transport stream for its start before it reached the converted file
    static std::map<std::string, std::vector<std::pair<std::string, map<string, string>>>> lineMade;
    string lineKey = codec + "\n" + lineStreamName + "\n" + m_convertDefault + "\n" + m_convertStereo + "\n" +
                     (m_convertDisc ? "d" : "") + (m_convertAvchd ? "a" : "") + "\n" + m_convertFfmpeg;
    for (const auto& [k, v] : addParams) lineKey += "\n" + k + "=" + v;
    if (const auto known = lineMade.find(lineKey); known != lineMade.end())
    {
        if (known->second.empty())
            return false;
        for (const auto& [made, params] : known->second)
            addStream(made.substr(0, made.find('\n')), made.substr(made.find('\n') + 1), params);
        return true;
    }
    std::vector<std::pair<std::string, map<string, string>>> madeLines;
    const auto keep = [&](const bool done) -> bool
    {
        lineMade[lineKey] = done ? madeLines : decltype(madeLines)();
        return done;
    };
    const auto addMade = [&](const string& c, const string& name, const map<string, string>& params)
    {
        addStream(c, name, params);
        madeLines.emplace_back(c + "\n" + name, params);
    };

    const vector<string> files = splitQuotedStr(lineStreamName.c_str(), '+');
    // a line without a file (a meta line of commas) is left to the checks of the line (addStream), which name it
    if (files.empty() || trimStr(files[0]).empty())
        return false;
    const string file = unquoteStr(trimStr(files[0]));
    const string ext = strToLowerCase(extractFileExt(file));
    const string what = given != addParams.end()         ? "convert="
                        : besideGiven != addParams.end() ? "stereo="
                                                         : "--convert-audio";
    const auto refuse = [&](const string& why) -> bool
    {
        if (byDefault && given == addParams.end() && besideGiven == addParams.end())
        {
            // the choice of the MUXOPT line leaves such a track as it is, and says so; not for LPCM, whose rate
            // decides whether it is converted at all (LPCM at 48 kHz of a playlist is no such track)
            if (!m_quiet && codec != "A_LPCM")
                LTRACE(LT_WARN, 2,
                       "Warning: the " << codec << " track of " << lineStreamName
                                       << " is left as it is (--convert-audio): " << why);
            return keep(false);
        }
        THROW(ERR_USAGE, what << " on the " << codec << " line of " << lineStreamName << ": " << why)
    };
    if (files.size() != 1)
        return refuse(
            "a track of a join of files is not converted, as ffmpeg reads one file. Mux the join into "
            "one Matroska file first, and convert the track of that file.");
    // a name that is no file is refused before its tracks are read
    if (std::error_code ec;
        !discImage::isInside(file) && !std::filesystem::exists(pathOfFile(nameAlias::resolve(file)), ec) && !ec)
        return refuse("there is no such file.");
    if (ext == "mpls" || ext == "mpl" || ext == "iso" || addParams.count("dvd-title") || addParams.count("angle") ||
        addParams.count("subTrack") || addParams.count("subClip") || addParams.count("merge-ac3-file") ||
        addParams.count("merge-ac3-track") || std::filesystem::is_directory(pathOfFile(file)) ||
        !std::filesystem::is_regular_file(pathOfFile(file)))
        return refuse(
            "a track of a playlist, a disc or a disc title is not converted, as ffmpeg reads one file. Mux "
            "it into one Matroska file first, and convert the track of that file.");
    // the secondary sound of a disc (picture in picture, commentary) is E-AC-3 or DTS-HD, not what this makes
    if (addParams.count("secondary"))
        return refuse(
            "a secondary sound track is not converted: a disc carries secondary sound as E-AC-3 or DTS-HD, "
            "and the conversion makes AC-3 or LPCM. Leave out secondary to convert it as a main track.");

    audioConvert::Spec spec;
    audioConvert::Spec beside;
    if (!specText.empty())
        if (const string why = audioConvert::parse(specText, spec); !why.empty())
            THROW(ERR_USAGE, "convert=" << specText << " on the " << codec << " line of " << lineStreamName << ": "
                                        << why
                                        << ". Examples: convert=ac3, convert=ac3:448, convert=lpcm:24, "
                                           "convert=ac3:224:stereo.")
    if (!besideText.empty())
    {
        if (const string why = audioConvert::parse(besideText, beside); !why.empty())
            THROW(ERR_USAGE, "stereo=" << besideText << " on the " << codec << " line of " << lineStreamName << ": "
                                       << why << ". Examples: stereo=ac3, stereo=ac3:224, stereo=lpcm.")
        beside.stereo = true;
    }

    // What the track is, from its listing
    const int track = addParams.count("track") ? strToInt32(addParams.find("track")->second.c_str()) : 0;
    audioConvert::Source source;
    source.file = file;
    source.codec = codec;
    CheckStreamRez listed;  // the track as the listing gives it
    bool isListed = false;
    bool mp4Anchor = false;
    int64_t mp4AnchorNs = 0;
    int64_t mp4SkipNs = 0;
    string readExt = ext;
    {
        DetectStreamRez found;
        {
            struct Quiet
            {
                struct NullBuffer final : std::streambuf
                {
                    int overflow(const int c) override { return traits_type::not_eof(c); }
                } null;
                std::streambuf* out = std::cout.rdbuf(&null);
                std::streambuf* err = std::cerr.rdbuf(&null);
                const bool lastMsg = sLastMsg;
                const int flags = V3_flags;
                const std::array<unsigned, 6> hdr10 = keptHdr10();
                const bool wasSilent = traceWarnings::silent;
                Quiet() { traceWarnings::silent = true; }
                Quiet(const Quiet&) = delete;
                Quiet& operator=(const Quiet&) = delete;
                ~Quiet()
                {
                    std::cout.rdbuf(out);
                    std::cerr.rdbuf(err);
                    sLastMsg = lastMsg;
                    V3_flags = flags;
                    std::copy(hdr10.begin(), hdr10.end(), HDR10_metadata);
                    traceWarnings::silent = wasSilent;
                }
            } quiet;
            try
            {
                // the kind of container by the name the file is read as: an MP4 named .mkv is read as an MP4
                readExt = strToLowerCase(extractFileExt(readAsName(file, ext)));
            }
            catch (...)
            {
            }
            try
            {
                found = DetectStreamReader(m_readManager, file, false);
            }
            catch (...)
            {
            }
            // ** THE SOUND OF AN MP4 IS PUT WHERE THE MUX PUTS IT. ** By the start of the track's edit, which the mux
            // puts after its first picture by the track's start and the pictures a cut file keeps (MovDemuxer).
            // Aligned to ffmpeg's first picture, the converted sound of a file cut inside a picture came half a
            // picture (20 ms at 25 fps) late: ffmpeg starts the pictures at the next whole one, the edit list inside
            // the one before. Read here, where the reader's warnings are not said a second time.
            const bool mp4Kind =
                readExt == "mp4" || readExt == "mov" || readExt == "m4a" || readExt == "m4v" || readExt == "3gp";
            bool video = false;
            for (const CheckStreamRez& s : found.streams)
                video = video || (!s.codecInfo.programName.empty() && s.codecInfo.programName[0] == 'V');
            if (mp4Kind && track != 0 && video)
                try
                {
                    MovDemuxer probe(m_readManager);
                    probe.openFile(file);
                    std::map<int32_t, TrackInfo> tracks;
                    probe.getTrackList(tracks);
                    if (const auto t = tracks.find(track); t != tracks.end())
                    {
                        const auto ns = [&](const char* key) -> int64_t
                        {
                            const auto it = t->second.m_srcParams.find(key);
                            return it == t->second.m_srcParams.end() ? 0 : strtoll(it->second.c_str(), nullptr, 10);
                        };
                        mp4Anchor = true;
                        mp4AnchorNs = ns("srcstartdelay") + ns("srcvideolead");
                        mp4SkipNs = ns("srccodecdelay");
                    }
                }
                catch (...)
                {
                }
        }
        const CheckStreamRez* stream = nullptr;
        for (const CheckStreamRez& s : found.streams)
            if (s.codecInfo.programName == codec && (track == 0 || s.trackID == track))
            {
                stream = &s;
                break;
            }
        // A line whose track is not a track of that codec is left to the checks of the line (addStream), which say
        // what is wrong with it; a raw file of its own is listed without a track number
        if (!stream && (track != 0 || !found.streams.empty()))
        {
            // ** A CONVERSION ASKED ON AN A_LPCM LINE OF PACKED SOUND IS REFUSED WITH THE REASON. ** Such a track was
            // listed as LPCM, and its samples were converted: noise, made into AC-3 or LPCM without a word. It is
            // listed as the coded sound it holds now, so the line names no A_LPCM track of the listing: the reason
            // is said here, with the line that muxes the sound.
            if (codec == "A_LPCM" && (given != addParams.end() || besideGiven != addParams.end()))
                for (const CheckStreamRez& s : found.streams)
                    if ((track == 0 || s.trackID == track) && s.streamDescr.find(BurstUnpacker::LISTED) != string::npos)
                        return refuse(
                            "the track holds coded sound packed for a digital output in its PCM samples, "
                            "and a conversion of the samples would be noise. Name the line " +
                            s.codecInfo.programName + ", as the listing gives the track, to mux the sound it holds.");
            if (!byDefault || given != addParams.end() || besideGiven != addParams.end())
                LTRACE(LT_WARN, 2,
                       "Warning: " << what << " on the " << codec << " line of " << lineStreamName
                                   << " is not done: the listing of the file has no " << codec << " track"
                                   << (track ? " " + std::to_string(track) : string()) << ".");
            return keep(false);
        }
        if (stream)
        {
            listed = *stream;
            isListed = true;
            const string& d = stream->streamDescr;
            const auto numberAfter = [&](const char* label, double& value) -> bool
            {
                const size_t at = d.find(label);
                if (at == string::npos)
                    return false;
                value = strToDouble(d.c_str() + at + strlen(label));
                return true;
            };
            double v = 0;
            if (numberAfter("Channels: ", v))
            {
                // "5.1" is six channels, "7.1" eight
                const size_t at = d.find("Channels: ") + 10;
                const int whole = strToInt32(d.c_str() + at);
                const size_t dot = d.find('.', at);
                source.channels = whole + (dot != string::npos && dot < at + 3 ? strToInt32(d.c_str() + dot + 1) : 0);
            }
            if (numberAfter("Sample Rate: ", v))
            {
                const size_t at = d.find("Sample Rate: ");
                const bool kHz = d.compare(d.find_first_not_of("0123456789.", at + 13), 3, "KHz") == 0 ||
                                 d.compare(d.find_first_not_of("0123456789.", at + 13), 3, "kHz") == 0;
                source.rate = static_cast<int>(std::lround(kHz ? v * 1000 : v));
                // a listing in whole kHz says 44 for 44.1 kHz and 88 for 88.2 kHz
                for (const int exact : {11025, 22050, 44100, 88200, 176400})
                    if (source.rate == exact / 1000 * 1000)
                        source.rate = exact;
            }
            if (numberAfter("Bitrate: ", v))
                source.kbps = static_cast<int>(v);
            if (numberAfter("Bits per sample: ", v))
                source.bits = static_cast<int>(v);
        }
    }
    const CheckStreamRez* const stream = isListed ? &listed : nullptr;
    // ** PACKED SOUND IN THE PCM OF A CONTAINER IS NOT CONVERTED. ** To ffmpeg such a track is the PCM its container
    // names, and the converted sound would be made of the samples that hold the bursts: noise.
    if (stream && stream->streamDescr.find(BurstUnpacker::LISTED_IN_PCM) != string::npos)
        return refuse(
            "the track holds its sound packed for a digital output in PCM samples, which ffmpeg reads as "
            "samples. Demux the track to a file of its frames first, and convert that file.");
    // LPCM is converted by the MUXOPT choice only at a rate a disc does not have, or with too many channels for
    // 192 kHz: decided before the start of a transport stream is read (up to 1 GB), and kept for the second pass
    if (byDefault && specText.empty() && given == addParams.end() && codec == "A_LPCM" &&
        (source.rate == 48000 || source.rate == 96000 || (source.rate == 192000 && source.channels <= 6) ||
         source.rate == 0))
    {
        if (besideText.empty())
            return keep(false);
        auto p = addParams;
        p["convert"] = "none";
        return convertLine(codec, lineStreamName, p);
    }
    // Opus is decoded at 48 kHz whatever its header names as the rate of what was encoded (44.1 kHz from a CD)
    if (codec == "A_OPUS")
        source.rate = 0;
    source.avchd = m_convertAvchd;
    source.lossless = codec == "A_FLAC" || codec == "A_ALAC" || codec == "A_WAVPACK4" || codec == "A_LPCM";
    if (source.lossless)
        source.kbps = 0;
    const bool matroska =
        readExt == "mkv" || readExt == "mka" || readExt == "mks" || readExt == "mk3d" || readExt == "webm";
    // ffmpeg's number of the track (checked by audioConvert::run against the codec): Matroska by its place (ffmpeg
    // gives its streams no id); MP4 by the tkhd track_ID (tsMuxeR numbers its tracks by their place: a file with
    // IDs 101 and 201 or a removed track had no such stream); a program stream's MPEG audio by its whole start code
    // (0x1C0, where tsMuxeR has 0xC0: the private stream's sub-ids agree); a transport stream by its PID.
    const bool mp4 = readExt == "mp4" || readExt == "mov" || readExt == "m4a" || readExt == "m4v" || readExt == "3gp";
    const bool programStream = readExt == "vob" || readExt == "mpg" || readExt == "mpeg" || readExt == "m2p" ||
                               readExt == "evo" || readExt == "vro" || readExt == "mod" || readExt == "ps";
    if (track == 0)
        source.map = "0:a:0";
    else if (matroska)
        source.map = "0:" + std::to_string(stream && stream->streamPlace >= 0 ? stream->streamPlace : track - 1);
    else if (mp4 && stream && stream->containerNumber > 0)
        source.map = "0:i:" + std::to_string(stream->containerNumber);
    else if (programStream && track >= 0xC0 && track <= 0xDF)
        source.map = "0:i:" + std::to_string(0x100 + track);
    else
        source.map = "0:i:" + std::to_string(track);
    // ** THE CONVERTED SOUND BEGINS WHERE THE MUX BEGINS THE FILM. ** The start of the track is measured against the
    // start the mux gives the video: a Matroska file from the first block of its video (MatroskaDemuxer), a
    // transport stream from its first picture the mux keeps, which can be a group of pictures later than the first
    // in the file where the first parameter sets are not at the start of their PES (TSDemuxer::skipsLeadingPes).
    // ffmpeg's earliest picture was taken: on such a stream the converted sound came 2 s late.
    source.firstPacket = matroska;
    source.clockMayJump = programStream || readExt == "ts" || readExt == "m2ts" || readExt == "mts" || readExt == "m2t";
    if (readExt == "ts" || readExt == "m2ts" || readExt == "mts" || readExt == "m2t")
    {
        bool known = false;
        const int64_t reference = tsVideoReference(m_readManager, file, track, &known);
        if (known)
        {
            source.timeKnown = true;
            source.wrapsAt33Bits = true;
            source.startSeconds = static_cast<double>(reference % (1LL << 33)) / 90000.0;
        }
    }
    else if (programStream && track != 0)
    {
        // a program stream from the first picture the mux keeps, as its sound is measured (psTrackStart): ffmpeg's
        // earliest picture takes the pictures before the first sequence header, which the mux leaves out
        bool known = false, referenceKnown = false;
        int64_t reference = 0;
        psTrackStart(m_readManager, file, track, &known, &reference, &referenceKnown);
        if (referenceKnown)
        {
            source.timeKnown = true;
            source.wrapsAt33Bits = true;
            source.startSeconds = static_cast<double>(reference) / 90000.0;
        }
    }
    else if (mp4 && mp4Anchor)
    {
        source.soundAnchor = true;
        source.anchorSeconds = static_cast<double>(mp4AnchorNs) / 1e9;
        source.editSkipSeconds = static_cast<double>(mp4SkipNs) / 1e9;
    }

    if (byDefault && specText.empty() && given == addParams.end())
    {
        if (const string why = audioConvert::parse(m_convertDefault, spec); !why.empty())
            THROW(ERR_USAGE, "--convert-audio=" << m_convertDefault << ": " << why)
        if (m_convertStereo == "only")
            spec.stereo = true;
        else if (m_convertStereo == "both" && besideText.empty() && source.channels > 2)
        {
            beside = spec;
            beside.stereo = true;
            besideText = m_convertDefault;
        }
    }

    const string ffmpeg = dvLayer::ffmpegToUse(m_convertFfmpeg);
    if (ffmpeg.empty())
        THROW(ERR_SOURCE, "Track " << (track ? std::to_string(track) + " of " : string()) << file
                                   << " is to be converted (" << what << "), which needs ffmpeg, and none was found"
                                   << (m_convertFfmpeg.empty() ? string() : " at " + m_convertFfmpeg)
                                   << ". Give it with --ffmpeg=<file> on the MUXOPT line, or put ffmpeg beside "
                                      "tsMuxeR or on the search path. tsMuxeR does not come with ffmpeg.")

    map<string, string> params = addParams;
    for (const char* word : {"track", "convert", "stereo"}) params.erase(word);
    // The converted file is a raw file: the language the container gave the track, or the name of a raw file, is
    // given on the line, as the track had it (it came out as und)
    if (params.find("lang") == params.end())
    {
        string lang = stream ? (!stream->langTag.empty() ? stream->langTag : stream->lang) : string();
        if (lang.empty() && track == 0)
            lang = langFromFileName(file);
        if (!lang.empty())
            params["lang"] = lang;
    }
    // ** THE DELAY OF THE TRACK IS GIVEN ONCE. ** A converted file aligned to the picture has the start of the track
    // in it already (the sound is padded or trimmed from the picture): a timeshift= stands for the listed delay, as
    // the window writes it, so the track is moved by the difference; so is one of a transport stream without video,
    // aligned to the earliest sound of its program (tsVideoReference). A track of any other file with no video keeps
    // its own start: the timeshift= is applied as given, and the delay in the name of a raw file, which the made file
    // has not.
    int64_t givenTicks = 0;
    bool shiftGiven = false;
    if (const auto ts = params.find("timeshift"); ts != params.end())
    {
        if (!parseTimeToTicks(ts->second, "ms", &givenTicks))
            THROW(ERR_USAGE, "timeshift=" << ts->second
                                          << " is not a time. Write a number followed by ns, us, ms or s, such as "
                                             "-120ms or 1.5s; a number alone is in ms.")
        shiftGiven = true;
    }
    else if (const int64_t named = delayFromFileName(file); named != 0)
    {
        givenTicks = named * (INTERNAL_PTS_FREQ / 1000);
        shiftGiven = true;
    }
    const int64_t listedTicks = (stream ? stream->delay : 0) * (INTERNAL_PTS_FREQ / 1000);
    const string trackText = (track ? "Track " + std::to_string(track) + " of " : string("The track of ")) + file;
    // false where the MUXOPT choice leaves the track as it is (ffmpeg reads the times of the file otherwise)
    const auto convertOne = [&](const audioConvert::Spec& s, const map<string, string>& lineParams) -> bool
    {
        if (!m_quiet)
            LTRACE(LT_INFO, 2,
                   trackText << " (" << codec.substr(2) << ") is converted to " << audioConvert::describe(s, source)
                             << " by " << ffmpeg << ". This takes as long as reading the track.");
        readFiles::note(file);  // ffmpeg reads it, and the line then names the file it makes
        string made;
        bool aligned = false;
        if (const string why = audioConvert::run(ffmpeg, source, s, made, aligned); !why.empty())
        {
            if (byDefault && given == addParams.end() && besideGiven == addParams.end() &&
                why.rfind(audioConvert::TIMES_DIFFER, 0) == 0)
            {
                if (!m_quiet)
                    LTRACE(LT_WARN, 2,
                           "Warning: " << trackText << " is left as it is (--convert-audio): " << why << ".");
                return false;
            }
            THROW(ERR_SOURCE,
                  trackText << " could not be converted to " << audioConvert::describe(s, source) << ": " << why << ".")
        }
        const string sourceName = nameAlias::resolve(file);
        audioConvert::setDemuxName(made, sourceName, track);
        nameAlias::addShown(made, sourceName);
        map<string, string> p = lineParams;
        p.erase("timeshift");
        if (shiftGiven)
        {
            const int64_t shift = aligned ? givenTicks - listedTicks : givenTicks;
            if (shift != 0)
                p["timeshift"] = std::to_string(shift / (INTERNAL_PTS_FREQ / 1000000)) + "us";
        }
        addMade(audioConvert::codecOf(s), "\"" + made + "\"", p);
        return true;
    };
    const auto asItIs = [&]
    {
        auto p = addParams;
        p.erase("convert");
        p.erase("stereo");
        return p;
    };
    bool leftAlone = false;
    if (spec.kind != audioConvert::Spec::Kind::none)
    {
        if (!convertOne(spec, params))
        {
            leftAlone = true;
            addMade(codec, lineStreamName, asItIs());
        }
    }
    else
        addMade(codec, lineStreamName, asItIs());
    if (beside.kind != audioConvert::Spec::Kind::none && !leftAlone)
    {
        // the stereo track is not the one a player starts with
        map<string, string> besideParams = params;
        besideParams.erase("default");
        besideParams.erase("forced");
        convertOne(beside, besideParams);
    }
    return keep(true);
}

// Whether a file begins as an XML file does: an XML declaration or a BDN element, after a UTF-8 byte order mark and
// white space. A .sup file begins with "PG", a container with its own signature.
static bool startsAsXml(const std::string& fileName)
{
    File file;
    if (!file.open(fileName.c_str(), File::ofRead | File::ofOpenExisting))
        return false;  // the reader says why it cannot be opened
    uint8_t head[64]{};
    const int len = file.read(head, sizeof(head));
    file.close();
    int at = len >= 3 && head[0] == 0xEF && head[1] == 0xBB && head[2] == 0xBF ? 3 : 0;
    while (at < len && (head[at] == ' ' || head[at] == '\t' || head[at] == '\r' || head[at] == '\n')) ++at;
    const auto startsWith = [&](const char* text)
    {
        const auto n = static_cast<int>(strlen(text));
        return len - at >= n && memcmp(head + at, text, n) == 0;
    };
    return startsWith("<?xml") || startsWith("<BDN");
}

// An .mnu file that begins with an IG record
static bool isIgFile(const std::string& fileName)
{
    File file;
    if (strToLowerCase(extractFileExt(fileName)) != "mnu" ||
        !file.open(fileName.c_str(), File::ofRead | File::ofOpenExisting))
        return false;
    uint8_t head[64]{};
    const int len = file.read(head, sizeof(head));
    return IGStreamReader::checkStream(head, len).codecInfo.codecID != 0;
}

// What an S_HDMV/IGS line cannot have: another kind of file, a join, and the parameters of other kinds of tracks
static void checkIgLine(const std::vector<std::string>& fileList, const std::map<std::string, std::string>& addParams)
{
    for (const std::string& name : fileList)
        if (const std::string file = unquoteStr(trimStr(name)); strToLowerCase(extractFileExt(file)) != "mnu")
            THROW(ERR_USAGE, file << " cannot be read on an S_HDMV/IGS line: an IG stream is read from an .mnu file. "
                                     "Nothing was written.")
    if (fileList.size() > 1)
        THROW(ERR_USAGE, "IG files (.mnu) cannot be joined. Give each one a line of its own. Nothing was written.")
    static const std::set<std::string> taken = {"lang", "timeshift", "track-name"};
    for (const auto& [name, value] : addParams)
        if (isKnownTrackParam(name) && taken.count(name) == 0)
            THROW(ERR_USAGE, name << " cannot be used on an S_HDMV/IGS line. It takes lang= and timeshift=. "
                                     "Nothing was written.")
}

// Whether the source states that the pictures of a video track last the same: every step it gives is the length of a
// picture or a whole number of them (pictures left out), each to within the source's tick. With edgesFree, the
// first and the last picture of the track are not counted. false where the source gives no steps.
static bool rateIsConstant(AbstractDemuxer& demuxer, const int pid)
{
    AbstractDemuxer::TrackSteps steps;
    if (pid > 0 && !demuxer.getTrackSteps(static_cast<uint32_t>(pid), steps))
    {
        if (steps.tooLargeToCheck)
            LTRACE(LT_INFO, 2,
                   "No frame rate was written: no index of this track was found to check the rate quickly. Give fps= "
                   "to set it"
                       << (StreamReport::wanted ? "." : ", or run --scan to measure it."));
        return false;
    }
    // a tick of half a frame or more cannot tell a picture from the next
    if (pid <= 0 || steps.frame <= 0 || steps.tolerance < 0 || steps.tolerance >= steps.frame / 2 + steps.frame % 2 ||
        steps.parts.empty())
        return false;
    // a length of a whole number of frames (k at least minFrames), to within the tolerance
    const auto fits = [&](const int64_t length, const int64_t minFrames)
    {
        if (length < 0 || length > INT64_MAX - steps.frame)
            return false;
        const int64_t k = std::max<int64_t>(minFrames, (length + steps.frame / 2) / steps.frame);
        if (k > INT64_MAX / steps.frame)
            return false;
        return std::llabs(length - k * steps.frame) <= steps.tolerance;
    };
    int64_t counted = 0;
    for (size_t p = 0; p < steps.parts.size(); ++p)
    {
        const auto& runs = steps.parts[p];
        int64_t span = 0;  // the length of the part, which must also be whole frames: no drift over its steps
        for (size_t r = 0; r < runs.size(); ++r)
        {
            int64_t count = runs[r].first;
            if (steps.edgesFree && p == 0 && r == 0)
                count--;  // the first picture
            if (steps.edgesFree && p + 1 == steps.parts.size() && r + 1 == runs.size())
                count--;  // the last picture
            if (count <= 0)
                continue;
            if (!fits(runs[r].second, 1))
                return false;
            if (runs[r].second > 0 && count > (INT64_MAX - span) / runs[r].second)
                return false;
            span += count * runs[r].second;
            counted += count;
        }
        if (!fits(span, 0))
            return false;
    }
    for (const int64_t t : steps.grid)
        if (t < steps.grid.front() || !fits(t - steps.grid.front(), 0))
            return false;
    return counted >= 8;
}

int METADemuxer::addStream(const string& codecName, const string& lineStreamName, const map<string, string>& addParams)
{
    // Each file of the line, a join included, by the name it is read as: a container under another name gets the
    // second name of what it is (readAsName), which every test of the extension below then sees
    string codecStreamName;
    {
        const std::vector<std::string> files = extractFileList(lineStreamName);
        bool renamed = false;
        std::vector<std::string> named;
        for (const std::string& f : files)
        {
            named.push_back(readAsName(f, strToLowerCase(extractFileExt(f))));
            renamed = renamed || named.back() != f;
        }
        if (!renamed)
            codecStreamName = lineStreamName;
        else
            for (size_t i = 0; i < named.size(); ++i) codecStreamName += (i ? "+" : "") + quoteStr(named[i]);
    }
    // the reader's codec: the one asked for, or PGS for an ASS or SSA track drawn with libass
    string codec = codecName;
    int32_t pid = 0;
    auto tmpitr = addParams.find("track");
    if (tmpitr != addParams.end())
        pid = strToInt32(tmpitr->second.c_str());
    // An ASS or SSA script file, or an Ogg file, is read as the Matroska file of its tracks (assFile.h, oggFile.h):
    // track 1 without track=
    bool assFile = false;
    for (const std::string& part : splitQuotedStr(codecStreamName.c_str(), '+'))
        assFile = prepareMemorySource(unquoteStr(trimStr(part))) || assFile;
    if (assFile && pid == 0)
        pid = 1;

    // A track has two parts, 1 and 2. subTrack=0 or 3 was taken as asked, the track then gave nothing, and the job was
    // refused as if the codec on the line were wrong. Without track= the line names an elementary stream, which is
    // read whole: subTrack= on it was dropped without a word, where the same stream in an MP4 file is refused.
    //
    // ** EXCEPT A RAW H.264 MVC STREAM (#58). ** A .264, .h264 or .mvc file is read by the combined AVC/MVC demuxer
    // when its line names a part (ContainerToReaderWrapper::openStream): subTrack=1 is its MVC view and subTrack=2 its
    // AVC view, as the listing gives them, and it is how the window and 2.20.0 split such a file. The check above
    // refused it, and a 3D stream could no longer be muxed from a meta the window wrote. It is taken again, for a
    // line whose every file is such a stream.
    const auto rawMvcFile = [](const std::string& name)
    {
        const std::string ext = strToLowerCase(extractFileExt(unquoteStr(trimStr(name))));
        return ext == "264" || ext == "h264" || ext == "mvc";
    };
    const std::vector<std::string> lineFiles = splitQuotedStr(codecStreamName.c_str(), '+');
    const bool rawMvcLine = !lineFiles.empty() && std::all_of(lineFiles.begin(), lineFiles.end(), rawMvcFile);
    tmpitr = addParams.find("subTrack");
    if (tmpitr != addParams.end())
    {
        const std::string part = trimStr(tmpitr->second);
        if (part != "1" && part != "2")
            THROW(ERR_USAGE, "subTrack=" << tmpitr->second << " on the " << codec << " line of "
                                         << unquoteStr(codecStreamName)
                                         << " is not a part of a track: subTrack is 1 or 2. For a dual layer Dolby "
                                            "Vision track 1 is the base layer and 2 the enhancement layer; for a "
                                            "combined AVC/MVC track 1 is the MVC part and 2 the AVC part.")
        if (pid == 0 && rawMvcLine)
            pid = strToInt32(part);  // the track of the combined demuxer: 1 the MVC view, 2 the AVC view
        else if (pid == 0)
            THROW(ERR_USAGE, "subTrack= on the " << codec << " line of " << unquoteStr(codecStreamName)
                                                 << " picks a part of the track that track= names in a container "
                                                    "file (MKV, MP4, TS). Without track=, subTrack= splits only a "
                                                    "raw H.264 MVC stream (.264, .h264, .mvc); this file is read "
                                                    "whole. Leave subTrack= out, or name the track of a container "
                                                    "with track=.")
        else
            pid = SubTrackFilter::pidToSubPid(pid, strToInt32(part));
    }

    vector<string> fileList;
    string unquotedStreamName = unquoteStr(codecStreamName);
    string fileExt = strToLowerCase(extractFileExt(codecStreamName));
    std::vector<MPLSParser> mplsInfoList;
    std::vector<ClipPart> clipParts;  // the part of each clip that is muxed (cutPlayItems); empty for whole clips
    bool anyPart = false;
    std::vector<FileListIterator::ClipTimes> clipTimes;  // of the clips of a playlist (FileListIterator::setPlaylist)

    // filds for SS PG
    int leftEyeSubStreamIdx = -1;
    int rightEyeSubStreamIdx = -1;
    bool isSSPG = false;
    int ssPGOffset = 0xff;
    int alignedSubStreamIdx[2] = {-1, -1};
    uint8_t alignedOffset[2] = {0xff, 0xff};
    ////

    bool isSubStream = (codec == h264DepCodecInfo.programName) || addParams.find("subClip") != addParams.end();
    // angle= chooses the angle of a Blu-ray playlist (a DVD title takes it where title= is read)
    int angle = 1;
    if (const auto a = addParams.find("angle"); a != addParams.end())
    {
        const string& v = a->second;
        if (fileExt != "mpls" && fileExt != "mpl")
            THROW(ERR_USAGE, "angle= on the line of " << codecStreamName
                                                      << " chooses the angle of a Blu-ray playlist or of a title of a "
                                                         "disc (title=), and this is neither.")
        if (v.empty() || v.size() > 2 || v.find_first_not_of("0123456789") != string::npos || std::stoi(v) < 1)
            THROW(ERR_USAGE, "angle=" << v << " is no angle: give its number, from 1.")
        angle = std::stoi(v);
    }
    if (fileExt == "mpls" || fileExt == "mpl")
    {
        mplsInfoList = getMplsInfo(codecStreamName, angle);
        vector<string> mplsNames = splitQuotedStr(codecStreamName.c_str(), '+');
        for (size_t k = 0; k < mplsInfoList.size(); ++k)
        {
            MPLSParser& mplsInfo = mplsInfoList[k];
            unquotedStreamName = unquoteStr(mplsNames[k]);
            for (size_t i = 0; i < mplsInfo.m_playItems.size(); ++i)
            {
                string playItemName;
                if (isSubStream)
                {
                    if (mplsInfo.m_mvcFiles.empty())
                    {
                        THROW(ERR_INVALID_CODEC_FORMAT,
                              "Current playlist file doesn't has MVC track info. Please, remove MVC track from the "
                              "track list")
                    }
                    // An empty entry is a play item that no sub play item of the 3D sub path names.
                    if (mplsInfo.m_mvcFiles.size() <= i || mplsInfo.m_mvcFiles[i].empty())
                        THROW(ERR_INVALID_CODEC_FORMAT,
                              "Bad playlist file: number of CLPI files for AVC and VMC parts do not match")
                    playItemName = mplsInfo.m_mvcFiles[i];
                }
                else
                {
                    playItemName = mplsInfo.m_playItems[i].fileName;
                }
                string fileName = mplsTrackToFullName(unquotedStreamName, playItemName);
                if (mplsInfo.isDependStreamExist && !fileExists(fileName))
                    fileName = mplsTrackToSSIFName(unquotedStreamName, mplsInfo.m_playItems[i].fileName);
                fileList.push_back(fileName);
                clipParts.push_back(isSubStream ? ClipPart() : mplsInfo.m_playItems[i].part);
                anyPart = anyPart || clipParts.back().isCut();
                const MPLSPlayItem& item = mplsInfo.m_playItems[i];
                clipTimes.emplace_back(item.part.isCut() ? -1 : int64_t{item.IN_time} * 2,
                                       item.part.isCut() ? -1 : int64_t{item.OUT_time} * 2);
            }

            MPLSStreamInfo streamInfo = mplsInfo.getStreamByPID(pid);
            // The playlist places its picture-in-picture video itself, with moves and a size of its own over time
            // (ExtensionData 1/1). That is not read: a disc places it by the pip options, and the playlist's own
            // placing was left out without a word.
            if (!m_quiet && (V3_flags & BLURAY_OUT) && !codec.empty() && codec[0] == 'V' &&
                addParams.find("secondary") != addParams.end() && mplsInfo.hasPipMetadata &&
                m_pipPlacingReported.insert(mplsNames[k]).second)
                LTRACE(LT_WARN, 2,
                       "Warning: the picture-in-picture video (track "
                           << pid << ") of playlist " << extractFileName2(unquotedStreamName)
                           << " is placed by the pip options (pipCorner, pipHOffset, pipVOffset, pipScale, pipLumma, "
                              "or their defaults). The position, size, moves and transparency the playlist gives it "
                              "are left out. The rest is muxed.");
            std::map<string, string> partParams = addParams;
            const std::string partLang = applyLangCodeStyle(streamInfo.language_code);
            if (partParams.find("lang") == partParams.end() && isLanguageCode(partLang) && partLang != "und")
                partParams["lang"] = partLang;
            if (streamInfo.stream_coding_type == StreamType::SUB_PGS && streamInfo.isSSPG)
            {
                // add refs to addition tracks for stereo subtitles
                leftEyeSubStreamIdx = addPGSubStream(codec, unquotedStreamName, partParams, streamInfo.leftEye);
                rightEyeSubStreamIdx = addPGSubStream(codec, unquotedStreamName, partParams, streamInfo.rightEye);

                isSSPG = streamInfo.isSSPG;
                ssPGOffset = streamInfo.SS_PG_offset_sequence_id;
            }
            // The aligned subtitles of the track (3D table), muxed with it as the eyes of a stereo one are. They were
            // offered as unrelated subtitles of the clip and written as ordinary ones without a language.
            for (int a = 0; a < 2 && streamInfo.stream_coding_type == StreamType::SUB_PGS; ++a)
            {
                const MPLSStreamInfo::AlignedRef& ref = a == 0 ? streamInfo.topAS : streamInfo.bottomAS;
                if (ref.pid == 0 || alignedSubStreamIdx[a] != -1)
                    continue;
                MPLSStreamInfo aligned;
                aligned.type = ref.type;
                aligned.streamPID = ref.pid;
                alignedSubStreamIdx[a] = addPGSubStream(codec, unquotedStreamName, partParams, &aligned);
                alignedOffset[a] = ref.offsetId;
            }
        }
    }
    else
    {
        fileList = extractFileList(codecStreamName);
    }

    if (m_keepEditions && fileList.size() > 1)
        THROW(ERR_USAGE, "--keep-editions keeps one Matroska file as it is stored, and cannot be used with a join.")

    // A Matroska file is played as a player plays it: by its ordered edition, or with the files linked after it.
    // Not with --keep-editions, which keeps the file as it is stored, editions and all.
    std::vector<JoinRange> timelineRanges;
    if (fileList.size() == 1 && !m_keepEditions)
    {
        const std::string ext = strToLowerCase(extractFileExt(fileList[0]));
        if (ext == "mkv" || ext == "mka" || ext == "mks" || ext == "mk3d" || ext == "webm")
        {
            std::string how;
            const std::vector<MatroskaPlayPart> parts = MatroskaDemuxer::playTimeline(fileList[0], how);
            if (!parts.empty())
            {
                if (m_timelinesReported.insert(fileList[0]).second)
                    LTRACE(LT_INFO, 2, "Reading " << fileList[0] << " as a player plays it: " << how << ".");
                fileList.clear();
                for (const MatroskaPlayPart& part : parts)
                {
                    fileList.push_back(part.file);
                    timelineRanges.push_back(part.range);
                }
            }
        }
    }

    // ** THE KEY IS THE FILE AND THE TRACK, NOT WHERE THE LINE NAMES IT OR HOW. ** It held the file's place in the line
    // and the name as written, so a file the second line names at another place (p2.ts alone, then "p1.ts"+"p2.ts"),
    // or another way (./p1.ts), was muxed a second time, and the same track came out twice. A file named twice in ONE
    // line, a join of a file with itself, is checked only against the lines before it.
    const auto fileKey = [](const string& name)
    {
        std::error_code ec;
        const std::filesystem::path p = pathOfName(name);
        std::filesystem::path c = std::filesystem::weakly_canonical(p, ec);
        if (ec)
            c = p;
        const string key = textOfPath(c, true);
#ifdef _WIN32
        return strToLowerCase(key);
#else
        return key;
#endif
    };
    const string trackPart =
        string(addParams.find("subClip") == addParams.end() ? "_track_" : "_subtrack_") + int32ToStr(pid);
    string lineKey;  // every file of this line, for telling a line that repeats an earlier one
    std::vector<string> keys;
    for (const auto& name : fileList)
    {
        keys.push_back(fileKey(name) + trackPart);
        lineKey += keys.back() + "|";
    }
    // ** A TEXT SUBTITLE TRACK CAN GO IN TWICE: AS TEXT AND DRAWN. ** A track of a file is read once, so a second line
    // for the same track was refused or left out. For text subtitles there is a use for two: the text as it is (ASS
    // with its styles, SRT), for a player that draws it, and beside it the same subtitles drawn into pictures, for a
    // player that only shows pictures. A second line for a text track that an earlier line muxes the other way (one
    // with keep-text, one without) reads its file once more. Only for an output that keeps text, a Matroska file or a
    // demux: any other draws both lines, and would get the same pictures twice.
    //
    // The file is read under a second name, which a reader of its own is kept by: the name with "./" before its last
    // part, the same file to the system, so that everything taken from the name or from files beside the source (its
    // language, the word forced, the clip information of a disc) is found as for the first line. The name is entered
    // as a second name of the file all the same (nameAlias.h), for a source that is itself read under another name
    // and for what is printed. The line has keys of its own, so a third line for the track is left out as before.
    if (codec == "S_TEXT/UTF8" && !fileList.empty() && addParams.find("subClip") == addParams.end() &&
        (m_matroskaOutput != 0 || m_demuxOutput))
    {
        const bool kept = addParams.count("keep-text") > 0;
        bool otherWay = true;
        for (const auto& key : keys)
        {
            const auto earlier = m_textTrackKept.find(key);
            // not where the second read is taken already: a third line is left out below, as it was
            otherWay &= earlier != m_textTrackKept.end() && earlier->second != kept &&
                        m_processedTracks.count(key + "|second") == 0;
        }
        if (otherWay)
        {
            LTRACE(LT_INFO, 2,
                   "Track " << pid << " of " << unquotedStreamName << " is muxed a second time, "
                            << (kept ? "as text beside the track drawn into pictures"
                                     : "drawn into pictures beside the track kept as text")
                            << ": the file is read once more for it.");
            lineKey.clear();
            for (size_t i = 0; i < fileList.size(); ++i)
            {
                const string given = unquoteStr(trimStr(fileList[i]));
                const size_t folder = given.find_last_of("/\\");
                // not a name a line reads under already, as "./x.mkv" beside "x.mkv": two readers on one name would
                // share its reader of the file, and split its blocks between them
                string second = given;
                do
                    second = folder == string::npos ? "./" + second
                                                    : second.substr(0, folder + 1) + "./" + second.substr(folder + 1);
                while (m_containerReader.m_demuxers.find(second) != m_containerReader.m_demuxers.end() ||
                       m_secondReads.count(second) > 0);
                m_secondReads.insert(second);
                nameAlias::add(second, nameAlias::resolve(given));
                fileList[i] = second;
                keys[i] += "|second";
                lineKey += keys[i] + "|";
            }
        }
        else
            for (const auto& key : keys) m_textTrackKept.try_emplace(key, kept);
    }
    // A track of a file named by an earlier line with subClip= and here without it, or the other way round, is the
    // same track: two readers read it, and closing the first freed what the second still used. It is refused.
    const string otherTrackPart =
        string(addParams.find("subClip") == addParams.end() ? "_subtrack_" : "_track_") + int32ToStr(pid);
    for (const auto& name : fileList)
    {
        if (m_processedTracks.count(fileKey(name) + otherTrackPart) == 0)
            continue;
        std::ostringstream which;
        which << codec << " from " << unquotedStreamName;
        if (pid)
            which << ", track " << pid;
        THROW(ERR_USAGE,
              which.str() << " is muxed by an earlier line of the meta file "
                          << (addParams.find("subClip") == addParams.end() ? "as the second view of 3D video"
                                                                           : "not as the second view of 3D video")
                          << ", and the same track of a file can be muxed only once.")
    }
    std::vector<string> taken;  // files of this line whose track an earlier line already reads
    for (int i = static_cast<int>(fileList.size()) - 1; i >= 0; --i)
    {
        if (m_processedTracks.find(keys[i]) != m_processedTracks.end())
        {
            taken.insert(taken.begin(), fileList[i]);
            fileList.erase(fileList.begin() + i);
            if (static_cast<size_t>(i) < timelineRanges.size())
                timelineRanges.erase(timelineRanges.begin() + i);
            if (static_cast<size_t>(i) < clipParts.size())
                clipParts.erase(clipParts.begin() + i);
            if (static_cast<size_t>(i) < clipTimes.size())
                clipTimes.erase(clipTimes.begin() + i);
        }
    }
    for (const auto& key : keys) m_processedTracks.insert(key);
    // A line that names only files an earlier line already muxes for this track, but not the same files as any
    // earlier line, would lose its part as well: the first file of a join alone after the join gave nothing. It is
    // refused like the line above. A line that repeats an earlier one exactly is still left out with a warning.
    const bool repeatsALine = m_processedLines.count(lineKey) != 0;
    m_processedLines.insert(lineKey);
    if (!taken.empty() && fileList.empty() && !repeatsALine)
    {
        std::ostringstream which;
        which << codec << " from " << unquotedStreamName;
        if (pid)
            which << ", track " << pid;
        THROW(ERR_USAGE, which.str() << " uses " << taken.front() << (taken.size() > 1 ? " and other files" : "")
                                     << " for a track an earlier line of the meta file already muxes, and the same "
                                        "track of a file can be muxed only once. Give each file to one line only.")
    }
    // A track of a file is read once, so a line that names some of the files of an earlier line for the same track
    // cannot have them. They were left out without a word, and the track started where the first remaining file does:
    // a join of two files of 10 s, after a line with the first one, gave the second file only, 10 s late.
    if (!taken.empty() && !fileList.empty())
    {
        std::ostringstream which;
        which << codec << " from " << unquotedStreamName;
        if (pid)
            which << ", track " << pid;
        THROW(ERR_USAGE, which.str() << " uses " << taken.front() << (taken.size() > 1 ? " and other files" : "")
                                     << " for a track an earlier line of the meta file already muxes, and the same "
                                        "track of a file can be muxed only once. The line would lose that part. "
                                        "Give each file to one line only.")
    }
    if (fileList.empty())
    {
        // Every file this line names has already been taken by an earlier line asking for the
        // same track number, so this line adds nothing. It used to add nothing SILENTLY: a meta
        // naming the same subtitle file twice produced one track and said so nowhere, and the
        // second line simply was not there in the output.
        std::ostringstream which;
        which << codec << " from " << unquotedStreamName;
        if (pid)
            which << ", track " << pid;
        LTRACE(LT_WARN, 2,
               "Warning: " << which.str()
                           << " is already muxed by an earlier line of the meta file, so this line is ignored. "
                              "The same track cannot be muxed twice.");
        return -1;
    }

    // ** EACH PLAN OF A FILE ITS OWN READER. ** The tracks of one file are read by one reader, which the first line
    // that names the file opens, with that line's plan: its files, and the part of each clip a playlist plays. A later
    // line that names the same first file in another plan (another join of the same clip, or the clip of a playlist
    // where the first line names the file itself) was read through that reader all the same: every track of the file
    // came out as the first line plays it, and what was said of the later line's join was not what was muxed. A line
    // whose plan differs from that of the reader of its first file is read under a second name of its files, as a text
    // track read a second time is (above): the same files to the system, with a reader of their own. Lines of the same
    // plan share a reader, as before.
    if (pid > 0 && !SubTrackFilter::isSubTrack(pid))
    {
        const bool planned = fileList.size() > 1 || !timelineRanges.empty() || anyPart;
        const auto samePlan = [&](const ContainerToReaderWrapper::DemuxerData& reader)
        {
            const auto* other = dynamic_cast<const FileListIterator*>(reader.m_iterator);
            if (other == nullptr || !planned)
                return other == nullptr && !planned;
            const std::vector<std::string>& files = other->getFiles();
            if (files.size() != fileList.size())
                return false;
            for (size_t i = 0; i < files.size(); ++i)
                if (unquoteStr(trimStr(nameAlias::resolve(files[i]))) !=
                    unquoteStr(trimStr(nameAlias::resolve(fileList[i]))))
                    return false;
            const std::vector<JoinRange>& ranges = other->getRanges();
            if (ranges.size() != timelineRanges.size())
                return false;
            for (size_t i = 0; i < ranges.size(); ++i)
                if (ranges[i].startNs != timelineRanges[i].startNs || ranges[i].endNs != timelineRanges[i].endNs ||
                    ranges[i].offsetNs != timelineRanges[i].offsetNs)
                    return false;
            const std::vector<ClipPart>& parts = other->getClipParts();
            const size_t count = anyPart && timelineRanges.empty() ? fileList.size() : 0;
            if (parts.size() != count)
                return false;
            for (size_t i = 0; i < count; ++i)
            {
                const ClipPart& a = parts[i];
                const ClipPart b = i < clipParts.size() ? clipParts[i] : ClipPart();
                if (a.startPts != b.startPts || a.endPts != b.endPts || a.shownEnd != b.shownEnd ||
                    a.keepEndKey != b.keepEndKey || a.continuesPrevious != b.continuesPrevious ||
                    a.continuedByNext != b.continuedByNext || a.startShown != b.startShown ||
                    a.firstByte != b.firstByte || a.endByte != b.endByte || a.startCut != b.startCut)
                    return false;
            }
            return true;
        };
        // the names the files of this line are read under: as given, or the second names "./" makes
        const auto spelled = [](const string& name, const int times)
        {
            string given = unquoteStr(trimStr(name));
            const size_t folder = given.find_last_of("/\\");
            for (int k = 0; k < times; ++k)
                given = folder == string::npos ? "./" + given
                                               : given.substr(0, folder + 1) + "./" + given.substr(folder + 1);
            return given;
        };
        for (int times = 0;; ++times)
        {
            const string first = times == 0 ? fileList[0] : spelled(fileList[0], times);
            const auto reader = m_containerReader.m_demuxers.find(first);
            if (times > 0 && reader == m_containerReader.m_demuxers.end() && m_secondReads.count(first) == 0)
            {
                LTRACE(LT_INFO, 2,
                       "The " << codec << " line of track " << pid << " plays its file "
                              << unquoteStr(trimStr(fileList[0]))
                              << " in another way than an earlier line does: the file is read once more for it.");
                for (string& name : fileList)
                {
                    const string second = spelled(name, times);
                    m_secondReads.insert(second);
                    nameAlias::add(second, nameAlias::resolve(unquoteStr(trimStr(name))));
                    name = second;
                }
                break;
            }
            if (reader == m_containerReader.m_demuxers.end() || samePlan(reader->second))
            {
                if (times > 0)
                    for (string& name : fileList) name = spelled(name, times);
                break;
            }
        }
    }
    FileListIterator* listIterator = nullptr;
    if (fileList.size() > 1 || !timelineRanges.empty() || anyPart)
    {
        listIterator = new FileListIterator();
        m_iterators.push_back(listIterator);
        if (fileExt == "mpls" || fileExt == "mpl")
            listIterator->setPlaylist(clipTimes);
        for (size_t i = 0; i < fileList.size(); ++i)
            if (i < timelineRanges.size())
                listIterator->addFile(fileList[i], timelineRanges[i]);
            else if (anyPart && i < clipParts.size())
                listIterator->addFile(fileList[i], clipParts[i]);
            else
                listIterator->addFile(fileList[i]);
    }

    int64_t fileSize = 0;

    if (m_containerReader.m_demuxers.find(fileList[0]) == m_containerReader.m_demuxers.end())
    {
        File tmpFile;
        for (size_t i = 0; i < fileList.size(); ++i)
        {
            const string& fileName = fileList[i];
            if (const std::string hint = discSourceHint(fileName); !hint.empty())
                THROW(ERR_SOURCE, "Can't use " << fileName << " as a source: " << hint << ".")
            if (!tmpFile.open(fileName.c_str(), File::ofRead))
                THROW(ERR_SOURCE, "Can't open file: " << fileName << openFailureReason(fileName))
            int64_t tmpSize = 0;
            tmpFile.size(&tmpSize);
            // of a clip cut to a part, the bytes that are read
            if (anyPart && i < clipParts.size() && clipParts[i].isCut())
                tmpSize = (clipParts[i].endByte >= 0 ? (std::min)(clipParts[i].endByte, tmpSize) : tmpSize) -
                          (std::min)(clipParts[i].firstByte, tmpSize);
            fileSize += tmpSize;
            tmpFile.close();
        }
    }

    // delPulldown promises that the frame rate goes from 30 to 24 when pulldown is present.
    // Only the window kept that promise, by writing fps=24000/1001 into the meta itself. A meta
    // written by hand, or the command line, cleared the repeat flags and kept 29.97, so film played
    // a quarter too fast. Ask the stream, as the listing does, and supply the rate when it is
    // pulldown and nobody chose one. The same holds for H.264 and VC-1, whose readers remove the
    // pulldown as well: 144 pictures of H.264 film played in 4.8 s instead of 6.0.
    // A video track of a transport stream named on the line as another video codec than its data is was read as that
    // codec: the MPEG-2 video of a disc clip named V_MPEG4/ISO/AVC came out as the odd pictures the H.264 reader finds
    // in MPEG-2 data, and the mux said it was successful. Where the stream type the PMT gives is not the codec of the
    // line, the track is detected as the listing detects it, by its data (a PMT can name the wrong codec, and the
    // listing and the window then give the right one), and a line naming another video codec stops here.
    const auto videoCodecId = [](const std::string& name)
    {
        return name == "V_MPEG-2"                                       ? CODEC_V_MPEG2
               : name == "V_MPEG4/ISO/AVC" || name == "V_MPEG4/ISO/MVC" ? CODEC_V_MPEG4_H264
               : name == "V_MPEGH/ISO/HEVC"                             ? CODEC_V_MPEG4_H265
               : name == "V_MPEGI/ISO/VVC"                              ? CODEC_V_MPEG4_H266
               : name == "V_MS/VFW/WVC1"                                ? CODEC_V_VC1
                                                                        : 0;
    };
    const auto isVideoCodecId = [](const int id)
    {
        return id == CODEC_V_MPEG2 || id == CODEC_V_MPEG4_H264 || id == CODEC_V_MPEG4_H265 ||
               id == CODEC_V_MPEG4_H266 || id == CODEC_V_VC1;
    };
    if (pid > 0 && !SubTrackFilter::isSubTrack(pid) && fileList.size() == 1)
    {
        const std::string ext = strToUpperCase(extractFileExt(unquoteStr(trimStr(fileList[0]))));
        const int named = videoCodecId(codec);
        int pmtCodec = 0;
        if (named != 0 && (ext == "TS" || ext == "M2TS" || ext == "MTS" || ext == "M2T"))
        {
            TSDemuxer pmt(m_readManager, "");
            pmt.openFile(unquoteStr(trimStr(fileList[0])));
            std::map<int32_t, TrackInfo> tracks;
            pmt.getTrackList(tracks);
            if (const auto t = tracks.find(pid); t != tracks.end())
                switch (static_cast<StreamType>(t->second.m_trackType))
                {
                case StreamType::VIDEO_MPEG2:
                    pmtCodec = CODEC_V_MPEG2;
                    break;
                case StreamType::VIDEO_H264:
                case StreamType::VIDEO_MVC:
                    pmtCodec = CODEC_V_MPEG4_H264;
                    break;
                case StreamType::VIDEO_H265:
                    pmtCodec = CODEC_V_MPEG4_H265;
                    break;
                case StreamType::VIDEO_H266:
                    pmtCodec = CODEC_V_MPEG4_H266;
                    break;
                case StreamType::VIDEO_VC1:
                    pmtCodec = CODEC_V_VC1;
                    break;
                default:
                    pmtCodec = -1;  // another stream type: the data says what it is
                }
        }
        if (named != 0 && pmtCodec != 0 && pmtCodec != named)
        {
            const DetectStreamRez probe = DetectStreamReader(m_readManager, unquoteStr(trimStr(fileList[0])), false);
            for (const CheckStreamRez& s : probe.streams)
            {
                if (s.trackID != pid)
                    continue;
                const int found =
                    s.codecInfo.codecID == CODEC_V_MPEG4_H264_DEP ? CODEC_V_MPEG4_H264 : s.codecInfo.codecID;
                if (found != named && isVideoCodecId(found))
                    THROW(ERR_USAGE, "Track " << pid << " of " << unquoteStr(fileList[0]) << " is "
                                              << s.codecInfo.programName << ", but the line names " << codec
                                              << ". Name the track as the listing gives it. Nothing was written.")
                break;
            }
        }
    }

    // ** AN S_SUP LINE IS REFUSED. ** Its reader reads no subtitle at all, so the track was written empty, with a
    // warning only, and the job ended as a success. A .sup file of Blu-ray subtitles is read on an S_HDMV/PGS line.
    if (codec == "S_SUP")
        THROW(ERR_USAGE,
              "S_SUP is not supported: no subtitle is read from such a line. A .sup file of Blu-ray "
              "subtitles (PGS) is read on an S_HDMV/PGS line. Nothing was written.")
    // ** A BDN XML FILE ON A PGS LINE IS REFUSED. ** It was read as PGS, nothing in it was found, and the track was
    // written empty, with a warning only, and the job ended as a success.
    if (codec == "S_HDMV/PGS")
    {
        for (const std::string& name : fileList)
            if (const std::string file = unquoteStr(trimStr(name)); isIgFile(file))
                THROW(ERR_USAGE, file << " holds an IG stream, not PGS subtitles. It is read on an S_HDMV/IGS line. "
                                         "Nothing was written.")
            else if (startsAsXml(file))
                THROW(ERR_USAGE, file << " on the S_HDMV/PGS line is an XML file, as a BDN XML file is, not a .sup "
                                         "file. BDN XML input is not supported. Nothing was written.")
    }

    // An IG file is checked as a whole before anything is written
    IGStreamReader::FileTimes igTimes;
    if (codec == "S_HDMV/IGS" && !fileList.empty())
    {
        checkIgLine(fileList, addParams);
        igTimes = IGStreamReader::checkFile(unquoteStr(trimStr(fileList[0])));
    }

    // ** EVERY FILE OF A JOIN IS TESTED FOR ENCRYPTION. ** A reader tests the file it opens (checkEncryptedInput),
    // and the files after the first of a join, or the later clips of a playlist, are read without opening them: an
    // encrypted VOB or .m2ts there was muxed as noise and "Mux successful complete". Each one is tested here; a file
    // is tested once a job.
    if (fileList.size() > 1)
        for (const std::string& name : fileList)
        {
            const std::string file = unquoteStr(trimStr(name));
            const std::string ext = strToUpperCase(extractFileExt(file));
            if (ext == "M2TS" || ext == "MTS" || ext == "SSIF")
                checkEncryptedInput(file, true);
            else if (ext == "EVO" || ext == "VOB" || ext == "MPG" || ext == "MPEG")
                checkEncryptedInput(file, false);
        }

    // ** EVERY FILE OF A JOIN HOLDS THE CODEC OF ITS LINE. ** A join of elementary files is one stream to the reader,
    // which read the files after the first as the codec of the line too: an HEVC file joined to an H.264 one on an
    // H.264 line gave pictures of HEVC data, and "Mux successful complete", as the pictures of the first file were
    // enough for every check of the track. Joined the other way, the H.264 file was refused as multi-layer HEVC. Each
    // file of such a join is detected as the listing detects it, and a file of another video codec stops here.
    // The probe says nothing: what its reader has to say about the stream, the mux says again, and a file it cannot
    // read is left to the rules that follow.
    // The same held for a join of tracks named by track=, of MP4, Matroska or transport stream files: an H.264 track
    // joined to an HEVC one on an H.264 line gave the pictures of the first file and "Mux successful complete" (#65).
    // Each file's track of that number is detected as the listing detects it. And for sound: a DTS file joined to an
    // AC-3 one on an A_DTS line lost the AC-3 file without a word, as the half of the bytes the frames have to carry
    // (checkEmptyTracks) was reached by the DTS file alone. A file whose sound the listing gives under another line
    // name stops here too; the names of a family are one (AC-3, E-AC-3 and TrueHD are all A_AC3, DTS and DTS-HD
    // A_DTS, and TrueHD without its core may be given as A_MLP).
    // The probe is quiet, and leaves nothing behind: its lines, its warnings (counted for --scan), and the marks it
    // sets for the disc (V3_flags: the 4K size and the HDR kind of every video track of the file, which put the PGS
    // of a 1080p disc on the PIDs of a UHD one where only the sound of a join of UHD clips was named). Each file is
    // probed once a reading of the meta file (a cut at the start can make two), whatever lines name it. The clips of a
    // playlist are not: its table names the coding of every PID (below).
    // ** AND OF AV1, VP8, VP9, MPEG-4 ASP AND PRORES. ** The check knew the video codecs of a disc and VVC only: an
    // H.264 file joined to an AV1 one on a V_AV1 line was left out without a word, and on a V_VP9 line its bytes were
    // muxed as VP9 frames, both with "Mux successful"; a join of the other kinds stopped with a message that did not
    // say why. These lines are checked as the others are (the PMT check above keeps its own list).
    const auto joinVideoCodecId = [&videoCodecId](const std::string& name)
    {
        return name == "V_AV1"             ? CODEC_V_AV1
               : name == "V_VP8"           ? CODEC_V_VP8
               : name == "V_VP9"           ? CODEC_V_VP9
               : name == "V_MPEG4/ISO/ASP" ? CODEC_V_MPEG4_ASP
               : name == "V_PRORES"        ? CODEC_V_PRORES
                                           : videoCodecId(name);
    };
    const auto isJoinVideoCodecId = [&isVideoCodecId](const int id)
    {
        return isVideoCodecId(id) || id == CODEC_V_AV1 || id == CODEC_V_VP8 || id == CODEC_V_VP9 ||
               id == CODEC_V_MPEG4_ASP || id == CODEC_V_PRORES;
    };
    const auto soundLine = [](const std::string& name) { return name == "A_MLP" ? std::string("A_AC3") : name; };
    // A file detected as the listing detects it, quietly; `probes` keeps the answer, so a file is read once
    const auto quietProbe = [this](const std::string& file,
                                   std::map<std::string, DetectStreamRez>& probes) -> const DetectStreamRez&
    {
        auto cached = probes.find(file);
        if (cached == probes.end())
        {
            struct Quiet
            {
                struct NullBuffer final : std::streambuf
                {
                    int overflow(const int c) override { return traits_type::not_eof(c); }
                } null;
                std::streambuf* out = std::cout.rdbuf(&null);
                std::streambuf* err = std::cerr.rdbuf(&null);
                const bool lastMsg = sLastMsg;
                const int flags = V3_flags;
                const std::array<unsigned, 6> hdr10 = keptHdr10();
                const bool wasSilent = traceWarnings::silent;
                Quiet() { traceWarnings::silent = true; }
                Quiet(const Quiet&) = delete;
                Quiet& operator=(const Quiet&) = delete;
                ~Quiet()
                {
                    std::cout.rdbuf(out);
                    std::cerr.rdbuf(err);
                    sLastMsg = lastMsg;
                    V3_flags = flags;
                    std::copy(hdr10.begin(), hdr10.end(), HDR10_metadata);
                    traceWarnings::silent = wasSilent;
                }
            };
            DetectStreamRez probe;
            try
            {
                Quiet quiet;
                probe = DetectStreamReader(m_readManager, file, false);
            }
            catch (...)
            {
                probe = DetectStreamRez();  // a file it cannot read is left to the rules that follow
            }
            cached = probes.emplace(file, std::move(probe)).first;
        }
        return cached->second;
    };
    // The track of the line in a probe; none where the probe does not answer for it
    const auto trackOf = [pid](const DetectStreamRez& probe) -> const CheckStreamRez*
    {
        if (pid == 0)  // a container without track=: the mux says which track it would take
            return probe.streams.size() == 1 ? &probe.streams[0] : nullptr;
        for (const CheckStreamRez& s : probe.streams)
            if (s.trackID == pid)
                return &s;
        return nullptr;  // no track of that number: the mux says so
    };
    // Whether a codec that was found is another than the line's: the one rule for a file and for a playlist
    const int named = joinVideoCodecId(codec);
    const auto otherThanLine = [&](const CodecInfo& found)
    {
        const int foundId = found.codecID == CODEC_V_MPEG4_H264_DEP ? CODEC_V_MPEG4_H264 : found.codecID;
        const bool otherVideo = named != 0 && foundId != named && isJoinVideoCodecId(foundId);
        const bool otherSound =
            named == 0 && strStartWith(found.programName, "A_") && soundLine(found.programName) != soundLine(codec);
        return otherVideo || otherSound;
    };
    const bool codecLine =
        (named != 0 || strStartWith(codec, "A_")) && fileList.size() > 1 && !SubTrackFilter::isSubTrack(pid);
    // ** AND IN ONE FORM. ** Sound packed for a digital output in PCM samples is listed under the line name of the
    // coded sound it holds, and its reader tells the form of a track once, from the start of the first file. Plain
    // frames joined to packed sound, or packed sound joined to plain frames, were read in the form of the first
    // file: the sound of the other file was left out or read as noise, and the job ended as done. Such a join stops
    // here. An A_LPCM line reads every such file as the samples it is stored as, as before.
    int joinPacked = -1;  // the form of the first file of the join looked at: 1 packed, 0 plain frames
    size_t joinPackedFile = 0;
    if (codecLine && mplsInfoList.empty())
        for (size_t i = 0; i < fileList.size(); ++i)
        {
            const std::string file = unquoteStr(trimStr(fileList[i]));
            const CheckStreamRez* track = trackOf(quietProbe(file, m_joinProbes));
            if (track == nullptr)
                continue;
            const CodecInfo& found = track->codecInfo;
            // packed in the PCM of a container, or DTS packed in a WAV: listed as LPCM until such sound was taken out
            const bool packed = track->streamDescr.find(BurstUnpacker::LISTED) != std::string::npos;
            const bool storedAsPcm =
                packed && (track->streamDescr.find(BurstUnpacker::LISTED_IN_PCM) != std::string::npos ||
                           found.codecID == CODEC_A_DTS);
            if (!(codec == "A_LPCM" && storedAsPcm) && otherThanLine(found))
                THROW(ERR_USAGE, "File " << i + 1 << " of the join on the " << codec << " line, " << file
                                         << (pid > 0 ? ", track " + std::to_string(pid) : std::string()) << ", is "
                                         << found.displayName << ", not the codec of the line. Every file of a "
                                         << "join has to hold the codec of its line. Nothing was written.")
            if (named == 0 && codec != "A_LPCM" && strStartWith(found.programName, "A_"))
            {
                if (joinPacked < 0)
                {
                    joinPacked = packed ? 1 : 0;
                    joinPackedFile = i;
                }
                else if (packed != (joinPacked == 1))
                    THROW(ERR_USAGE,
                          "File " << i + 1 << " of the join on the " << codec << " line, " << file
                                  << (pid > 0 ? ", track " + std::to_string(pid) : std::string())
                                  << ", holds its sound "
                                  << (packed ? "packed for a digital output in PCM samples" : "as plain frames")
                                  << ", and file " << joinPackedFile + 1 << " holds it "
                                  << (packed ? "as plain frames" : "packed for a digital output in PCM samples")
                                  << ". The files of a join have to hold their sound in one form: demux the packed "
                                  << "sound to a file of its frames first, and join that. Nothing was written.")
            }
        }

    // ** AND SO DOES EVERY PLAYLIST OF A JOIN, BY ITS STREAM TABLE. ** The table of a playlist names the coding of
    // every PID of its clips, and a play item whose table contradicts it is left out where the playlist is read. The
    // playlists of a join were compared neither with one another nor with the line: a playlist whose sound on the PID
    // of the line is DTS, joined to one where it is AC-3, sent its DTS bytes to the AC-3 reader. The job ended with
    // "Reading buffer overflow", or with a word on the bytes that could not be used, or, where that playlist was short
    // against the others, with "Mux successful complete" and a stretch without sound. What the table of each playlist
    // of a join names for the PID is now held against the line by the rule for files, under the names the readers give
    // (the ones a listing prints), and the job stops before anything is written.
    // ** AND THE PLAYLISTS OF A JOIN HOLD ONE KIND OF STREAM ON A TRACK. ** Sound of one line name but of another kind
    // passes the rule of the line's codec, and a join of transport stream files with it is stopped by the rule of
    // kinds further down: an E-AC-3 playlist followed by an AC-3 one gave "Mux successful complete" with the times of
    // the AC-3 part standing still, and a DTS-HD one followed by a DTS one ended with "Reading buffer overflow". The
    // coding a table names is the type a clip's own table gives the track, so the playlists are compared as files are,
    // DTS-HD High Resolution against DTS-HD Master Audio too: a playlist of another kind than the first that has the
    // track stops the job.
    // ** NO CLIP IS OPENED WHERE THE TABLES ANSWER AND AGREE. ** A table answers with a coding of the list below: the
    // video and sound read from a disc here, its subtitles and menus. Where the table of a playlist of the join names
    // the PID, every playlist whose table does not name it, or names it with a coding that is none of the list, is
    // asked through the one clip its table is of (the play item the playlist is described by): the type that clip's
    // own table gives the PID is its kind, and its codec where that type is of the list. A line says so before the
    // clip is opened, once for a clip: the answer is kept for the job, for every line that asks and for a second
    // reading of the meta file. No other clip answers for a playlist: a clip beside the film, as a short logo before
    // it, may hold what it likes on a PID the film does not have. A playlist whose clip has no such PID is without
    // the track and no fault. A clip that cannot be read, and one of another name than a transport stream's (the
    // .ssif of a 3D playlist read without its .m2ts files), leaves its playlist unjudged; a line says so for the
    // first.
    // ** BEFORE THE JOB IS STOPPED, THE DATA IS ASKED. ** A table can name another codec than the clip holds, and the
    // line of a meta file is named by the data (a listing detects the clips): a right join of playlists whose tables
    // are wrong would be refused, with no way round. So a playlist that is about to stop the job, and for the rule
    // of kinds the playlist it is compared with, has that one clip detected quietly, as a file of a join is. Where
    // the data is of the kind the tables named, or tells none, the job stops; where it is of another kind, the data
    // is believed, a line says so, and the rules are asked again. A right join costs nothing by this: only a join
    // about to be refused is read. A table that names the same coding in every playlist while the clips differ is
    // not found by it.
    // Not judged: one playlist alone, a PID that no table of the join names (the streams that hang off another
    // track's entry, as the two views of a stereo subtitle), a line with subTrack=, and a line whose track is read
    // from other clips than the play items' own (the second view of a 3D playlist).
    const auto codecOfCoding = [](const StreamType coding) -> const CodecInfo*
    {
        switch (coding)
        {
        case StreamType::VIDEO_MPEG2:
            return &mpeg2CodecInfo;
        case StreamType::VIDEO_H264:
            return &h264CodecInfo;
        case StreamType::VIDEO_MVC:
            return &h264DepCodecInfo;
        case StreamType::VIDEO_H265:
            return &hevcCodecInfo;
        case StreamType::VIDEO_VC1:
            return &vc1CodecInfo;
        case StreamType::AUDIO_LPCM:
            return &lpcmCodecInfo;
        case StreamType::AUDIO_AC3:
            return &ac3CodecInfo;
        case StreamType::AUDIO_EAC3:
        case StreamType::AUDIO_EAC3_SECONDARY:
            return &eac3CodecInfo;
        case StreamType::AUDIO_TRUE_HD:
            return &trueHDCodecInfo;
        case StreamType::AUDIO_DTS:
            return &dtsCodecInfo;
        case StreamType::AUDIO_DTS_HD:
        case StreamType::AUDIO_DTS_HD_MA:
        case StreamType::AUDIO_DTS_HD_SECONDARY:
            return &dtshdCodecInfo;
        default:
            return nullptr;  // none of the video and sound read from a disc here
        }
    };
    // The kind a coding is, in the number a clip's own table gives the reader of the clip (TSDemuxer::getTrackList,
    // where a text subtitle stream has a number of its own); 0 for a coding that is none of the list
    const auto kindOfCoding = [&codecOfCoding](const StreamType coding)
    {
        if (coding == StreamType::SUB_TGS)
            return TRACKTYPE_SRT;
        const bool ofDisc =
            coding == StreamType::SUB_PGS || coding == StreamType::SUB_IGS || codecOfCoding(coding) != nullptr;
        return ofDisc ? static_cast<int>(coding) : 0;
    };
    // The kind the data of a detected track is, in the same numbers; 0 where the detection tells none of the list
    const auto kindOfData = [](const CheckStreamRez& track)
    {
        const std::string& name = track.codecInfo.displayName;
        StreamType coding = StreamType::RESERVED;
        if (name == mpeg2CodecInfo.displayName)
            coding = StreamType::VIDEO_MPEG2;
        else if (name == h264CodecInfo.displayName)
            coding = StreamType::VIDEO_H264;
        else if (name == h264DepCodecInfo.displayName)
            coding = StreamType::VIDEO_MVC;
        else if (name == hevcCodecInfo.displayName)
            coding = StreamType::VIDEO_H265;
        else if (name == vc1CodecInfo.displayName)
            coding = StreamType::VIDEO_VC1;
        else if (name == lpcmCodecInfo.displayName)
            coding = StreamType::AUDIO_LPCM;
        else if (name == ac3CodecInfo.displayName)
            coding = StreamType::AUDIO_AC3;
        else if (name == eac3CodecInfo.displayName)
            coding = track.isSecondary ? StreamType::AUDIO_EAC3_SECONDARY : StreamType::AUDIO_EAC3;
        else if (name == trueHDCodecInfo.displayName)
            coding = StreamType::AUDIO_TRUE_HD;
        else if (name == dtsCodecInfo.displayName)
            coding = StreamType::AUDIO_DTS;
        else if (name == dtshdCodecInfo.displayName && track.isSecondary)
            coding = StreamType::AUDIO_DTS_HD_SECONDARY;
        else if (name == dtshdCodecInfo.displayName && track.streamDescr.find("DTS Master Audio") != std::string::npos)
            coding = StreamType::AUDIO_DTS_HD_MA;
        else if (name == dtshdCodecInfo.displayName &&
                 track.streamDescr.find("DTS High Resolution") != std::string::npos)
            coding = StreamType::AUDIO_DTS_HD;
        return static_cast<int>(coding);
    };
    // A kind in the words of a message
    const auto kindName = [&codecOfCoding](const int kind) -> std::string
    {
        if (kind == TRACKTYPE_SRT)
            return "text subtitles";
        switch (static_cast<StreamType>(kind))
        {
        case StreamType::AUDIO_DTS_HD:
            return "DTS-HD High Resolution";
        case StreamType::AUDIO_DTS_HD_MA:
            return "DTS-HD Master Audio";
        case StreamType::AUDIO_DTS_HD_SECONDARY:
            return "DTS-HD as secondary sound";
        case StreamType::AUDIO_EAC3_SECONDARY:
            return "E-AC3 (DD+) as secondary sound";
        case StreamType::SUB_PGS:
            return "PGS subtitles";
        case StreamType::SUB_IGS:
            return "menu graphics";
        default:
            break;
        }
        if (const CodecInfo* known = codecOfCoding(static_cast<StreamType>(kind)))
            return known->displayName;
        return "stream type " + std::to_string(kind);
    };
    size_t clipsOfPlaylists = 0;
    for (const MPLSParser& mpls : mplsInfoList) clipsOfPlaylists += mpls.m_playItems.size();
    const bool playlistJoin = mplsInfoList.size() > 1 && lineFiles.size() == mplsInfoList.size() && pid > 0 &&
                              !isSubStream && clipsOfPlaylists == fileList.size();
    if (playlistJoin && fileList.size() > 1 && !SubTrackFilter::isSubTrack(pid))
    {
        enum class By
        {
            Nothing,
            PlaylistTable,
            ClipTable,
            ClipData
        };
        struct PlaylistAnswer
        {
            std::string clip;        // the clip of the play item whose table describes the playlist
            CodecInfo codec;         // what the playlist holds on the PID; codecID 0: no answer
            int kind = 0;            // the kind of stream on the PID; 0: no answer
            By by = By::Nothing;     // what gave the answer
            bool dataAsked = false;  // the clip was detected
        };
        std::vector<PlaylistAnswer> answers(mplsInfoList.size());
        const auto playlistName = [&lineFiles](const size_t k) { return unquoteStr(trimStr(lineFiles[k])); };
        bool tableNames = false;  // the table of a playlist of the join names the PID
        size_t first = 0;
        for (size_t k = 0; k < mplsInfoList.size(); first += mplsInfoList[k].m_playItems.size(), ++k)
        {
            const MPLSParser& mpls = mplsInfoList[k];
            if (mpls.m_playItems.empty())
                continue;
            PlaylistAnswer& answer = answers[k];
            const size_t item = (std::min)(mpls.chosenStnItem(), mpls.m_playItems.size() - 1);
            answer.clip = unquoteStr(trimStr(fileList[first + item]));
            const MPLSStreamInfo entry = mpls.getStreamByPID(pid);
            if (entry.streamPID == 0)
                continue;
            tableNames = true;
            answer.kind = kindOfCoding(entry.stream_coding_type);
            if (answer.kind != 0)
                answer.by = By::PlaylistTable;
            if (const CodecInfo* byTable = codecOfCoding(entry.stream_coding_type))
                answer.codec = *byTable;
        }
        // the types a clip's own table gives its PIDs, kept for the whole job
        static std::map<std::string, std::map<int32_t, int>> clipTypes;
        for (size_t k = 0; tableNames && k < mplsInfoList.size(); ++k)
        {
            PlaylistAnswer& answer = answers[k];
            if (answer.kind != 0 || answer.clip.empty())
                continue;
            auto known = clipTypes.find(answer.clip);
            if (known == clipTypes.end())
            {
                std::map<int32_t, int> types;
                const std::string ext = strToUpperCase(extractFileExt(answer.clip));
                if (ext == "TS" || ext == "M2TS" || ext == "MTS" || ext == "M2T")
                {
                    if (!m_quiet)
                        LTRACE(LT_INFO, 2,
                               "The stream table of playlist " << k + 1 << " of the join, " << playlistName(k)
                                                               << ", does not tell what track " << pid
                                                               << " is: its clip " << answer.clip << " is looked at.");
                    try
                    {
                        TSDemuxer probe(m_readManager, "");
                        probe.openFile(answer.clip);
                        std::map<int32_t, TrackInfo> tracks;
                        probe.getTrackList(tracks);
                        for (const auto& [id, info] : tracks) types[id] = info.m_trackType;
                    }
                    catch (...)
                    {
                        types.clear();
                    }
                    // no rule follows for a playlist: the mux reads the clip as it is
                    if (types.empty() && !m_quiet)
                        LTRACE(LT_INFO, 2,
                               "The clip could not be read for it: playlist " << k + 1 << " of the join is not judged "
                                                                              << "on its tracks.");
                }
                known = clipTypes.emplace(answer.clip, std::move(types)).first;
            }
            const auto type = known->second.find(pid);
            if (type == known->second.end() || type->second == 0)
                continue;
            answer.kind = type->second;
            answer.by = By::ClipTable;
            if (const CodecInfo* byClip = codecOfCoding(static_cast<StreamType>(type->second)))
                answer.codec = *byClip;
        }
        // The data of the one clip of a playlist, asked once a line; true where it is of another kind than the
        // tables named and is now the answer
        static std::map<std::string, DetectStreamRez> clipProbes;  // kept for a second reading of the meta file
        const auto askData = [&](const size_t k)
        {
            PlaylistAnswer& answer = answers[k];
            if (answer.dataAsked || answer.clip.empty())
                return false;
            answer.dataAsked = true;
            const CheckStreamRez* track = trackOf(quietProbe(answer.clip, clipProbes));
            const int data = track == nullptr ? 0 : kindOfData(*track);
            if (data == 0)
                return false;
            const bool same = data == answer.kind;
            if (!same && !m_quiet)
                LTRACE(LT_INFO, 2,
                       "The tables of playlist " << k + 1 << " of the join, " << playlistName(k) << ", name track "
                                                 << pid << " as " << kindName(answer.kind) << ", but its clip "
                                                 << answer.clip << " holds " << kindName(data)
                                                 << ": the clip is believed.");
            answer.kind = data;
            answer.codec = track->codecInfo;
            answer.by = By::ClipData;
            return !same;
        };
        const auto where = [&answers](const size_t k)
        {
            const PlaylistAnswer& answer = answers[k];
            return answer.by == By::ClipData    ? " in its clip " + answer.clip
                   : answer.by == By::ClipTable ? " by the table of its clip " + answer.clip
                                                : std::string(" by its stream table");
        };
        for (bool again = true; again;)
        {
            again = false;
            for (size_t k = 0; codecLine && !again && k < mplsInfoList.size(); ++k)
                if (answers[k].codec.codecID != 0 && otherThanLine(answers[k].codec))
                {
                    if (askData(k))
                        again = true;
                    else
                        THROW(ERR_USAGE, "Playlist " << k + 1 << " of the join on the " << codec << " line, "
                                                     << playlistName(k) << ", track " << pid << ", is "
                                                     << answers[k].codec.displayName << where(k)
                                                     << ", not the codec of the line. Every playlist of a join has to "
                                                     << "hold the codec of its line. Nothing was written.")
                }
            size_t firstWith = 0;  // the first playlist that has the track
            for (size_t k = 0; !again && k < mplsInfoList.size(); ++k)
            {
                if (answers[k].kind == 0)
                    continue;
                if (answers[firstWith].kind == 0)
                    firstWith = k;
                else if (answers[k].kind != answers[firstWith].kind)
                {
                    const bool firstOther = askData(firstWith);
                    if (askData(k) || firstOther)
                        again = true;
                    else
                        THROW(ERR_USAGE, "Playlist " << k + 1 << " of the join, " << playlistName(k) << ", has "
                                                     << kindName(answers[k].kind) << " on track " << pid << where(k)
                                                     << ", and playlist " << firstWith + 1 << " of the join has "
                                                     << kindName(answers[firstWith].kind) << where(firstWith)
                                                     << ". Every playlist of a join has to hold the same kind of "
                                                     << "stream on a track. Nothing was written.")
                }
            }
        }
    }

    map<string, string> readerParams = addParams;
    bool fpsFromPulldown = false;
    const int pulldownCodec = codec == "V_MPEG-2"          ? CODEC_V_MPEG2
                              : codec == "V_MPEG4/ISO/AVC" ? CODEC_V_MPEG4_H264
                              : codec == "V_MS/VFW/WVC1"   ? CODEC_V_VC1
                                                           : 0;
    if (pulldownCodec != 0 && addParams.count("delPulldown") && !addParams.count("fps"))
    {
        const DetectStreamRez probe = DetectStreamReader(m_readManager, fileList[0], false);
        for (const CheckStreamRez& s : probe.streams)
        {
            if (s.codecInfo.codecID != pulldownCodec || (pid && s.trackID != pid))
                continue;
            const size_t at = s.streamDescr.find("Frame rate: ");
            if (s.streamDescr.find("(pulldown)") == string::npos || at == string::npos)
                break;
            const double streamFps = strToDouble(s.streamDescr.substr(at + 12).c_str());
            const char* filmFps = fabs(streamFps - 29.97) < 0.01  ? "24000/1001"
                                  : fabs(streamFps - 30.0) < 0.01 ? "24"
                                                                  : nullptr;
            // H.264 says how long each picture is shown: the rate follows from that, at 59.94 and 60 as well (720p
            // film, its pictures doubled and tripled). A cadence that gives no standard rate keeps the rule above.
            double nearest = 0.003;  // of the rate: a probe of a few dozen pictures may end inside a cadence
            if (s.filmFps > 0.0)
                for (const auto& [rate, name] : {std::pair<double, const char*>{24000.0 / 1001, "24000/1001"},
                                                 {24.0, "24"},
                                                 {25.0, "25"},
                                                 {30000.0 / 1001, "30000/1001"},
                                                 {30.0, "30"}})
                    if (fabs(s.filmFps - rate) / rate < nearest)
                    {
                        nearest = fabs(s.filmFps - rate) / rate;
                        filmFps = name;
                    }
            if (filmFps)
            {
                readerParams["fps"] = filmFps;
                fpsFromPulldown = true;
                LTRACE(LT_INFO, 2,
                       "delPulldown: the " << s.codecInfo.displayName << " stream carries pulldown at " << streamFps
                                           << " fps, so it is muxed at " << filmFps << " fps.");
            }
            break;
        }
    }

    // DVD subtitles of a VOB take their colours from the IFO file of its title set (ProgramStreamDemuxer): without
    // one they are drawn in grey, which is said here, where such a track is muxed
    if (codec == "S_HDMV/PGS" && pid >= 0x20 && pid <= 0x3f && !fileList.empty())
    {
        const std::string first = unquoteStr(trimStr(fileList[0]));
        const std::string ext = strToUpperCase(extractFileExt(first));
        if ((ext == "VOB" || ext == "MPG" || ext == "MPEG" || ext == "EVO") && dvdSubtitleIdx(first).empty())
            LTRACE(LT_WARN, 2,
                   "Warning: track "
                       << pid << " of " << first
                       << " is DVD subtitles, which take their colours from the IFO file of the "
                          "title set. None that can be read is next to the file, so they are drawn in grey.");
    }
    // ** A MATROSKA OUTPUT KEEPS A SUBTITLE IN THE FORM ITS MATROSKA SOURCE HAS IT. ** The listing gives ASS, SSA and
    // WebVTT as SRT and VobSub and DVB as PGS, because every other output needs them that way, and the meta line says
    // so. Into a Matroska output they used to go converted as well: ASS lost its styles, colours and positions,
    // WebVTT its cue settings, and VobSub and DVB were drawn again as PGS. Copied, every block stays as it was, with
    // its CodecPrivate, its BlockAdditions and its times. Text is copied only when it is kept as text: without
    // keep-text it is drawn into pictures, as asked. WebM holds subtitles only as WebVTT in its own form.
    AbstractStreamReader* codecReader = nullptr;
    // A demux does the same for the text formats kept as text: they are written as .ass, .ssa or .vtt files instead
    // of SRT, which lost the styles and positions of ASS and the cue settings of WebVTT.
    if ((m_matroskaOutput || m_demuxOutput) && pid > 0 &&
        ((m_matroskaOutput && codec == "S_HDMV/PGS") || (codec == "S_TEXT/UTF8" && addParams.count("keep-text"))))
    {
        const std::string srcExt = strToUpperCase(extractFileExt(unquoteStr(trimStr(fileList[0]))));
        if (srcExt == "MKV" || srcExt == "MKA" || srcExt == "MKS" || srcExt == "MK3D" || srcExt == "WEBM" ||
            isMemorySourceExt(srcExt))
        {
            MatroskaDemuxer probe(m_readManager);
            probe.openFile(fileList[0]);
            MatroskaDemuxer::CopySource src;
            if (probe.getCopySource(pid, src))
            {
                const std::string& id = src.codecId;
                const bool text =
                    id == "S_TEXT/ASS" || id == "S_TEXT/SSA" || id == "S_TEXT/WEBVTT" || isWebmVttText(id);
                const bool bitmap = id == "S_VOBSUB" || id == "S_DVBSUB";
                // forced-pictures takes the forced pictures alone, which only the PGS reader can pick out: a copy of
                // VobSub kept every picture of the track, without a word (DVB pictures are never marked forced)
                const bool forcedOnly = id == "S_VOBSUB" && addParams.count("forced-pictures") > 0;
                const bool copy = !m_matroskaOutput       ? text && codec == "S_TEXT/UTF8"
                                  : m_matroskaOutput == 2 ? isWebmVttText(id)
                                                          : (text && codec == "S_TEXT/UTF8") ||
                                                                (bitmap && codec == "S_HDMV/PGS" && !forcedOnly);
                if (forcedOnly && codec == "S_HDMV/PGS" && m_matroskaOutput == 1)
                    LTRACE(LT_INFO, 2,
                           "Track " << pid << " of " << unquoteStr(fileList[0]) << " is " << id
                                    << ": forced-pictures takes its forced pictures alone, so it goes into the "
                                       "output drawn again as PGS.");
                if (copy)
                {
                    LTRACE(LT_INFO, 2,
                           "Track " << pid << " of " << unquoteStr(fileList[0]) << " is " << id
                                    << (m_matroskaOutput ? ", and is copied into the output as it is."
                                                         : ", and is written in that form."));
                    auto* copyReader = new MatroskaCopyStreamReader(id, std::move(src.codecPrivate),
                                                                    std::move(src.addMappings), src.maxBlockAddId);
                    copyReader->setTextFileOutput(!m_matroskaOutput);
                    copyReader->setSourceName("track " + std::to_string(pid) + " of " + unquoteStr(fileList[0]) +
                                              (fileList.size() > 1 ? " and the files joined to it" : ""));
                    codecReader = copyReader;
                }
            }
        }
        // WebVTT of an MP4 file (wvtt) the same way (WvttCueMerger): S_TEXT/WEBVTT, with the header of its vttC box as
        // CodecPrivate and each cue with its settings, identifier and comments, or D_WEBVTT/SUBTITLES in WebM, each cue
        // with its identifier and settings, without the comments and without CodecPrivate (WebM's rules keep WebVTT out
        // of CodecPrivate)
        else if (codec == "S_TEXT/UTF8" && addParams.count("keep-text"))
        {
            // ** A JOIN IS KEPT AS WEBVTT WHERE EVERY FILE OF IT HOLDS WEBVTT. ** A track has one form: a join of a
            // WebVTT file and a tx3g file was taken as WebVTT by its first file, the tx3g file then came as SRT text
            // where records were looked for, and the job failed. Such a join goes as SRT text, as it did before WebVTT
            // was kept in its own form; the cue settings, identifiers and comments of the WebVTT files are lost. Every
            // file of the join is looked at, so the warning comes whichever of them is first.
            // ** A TRACK KEPT AS WEBVTT IS HELD IN MEMORY **, every cue of it, so a track with more samples or cues
            // than that holds (MovDemuxer::wvttCopyOverLimit) goes as SRT text, with a warning.
            std::vector<uint8_t> header;
            std::string vttFile;    // the first file whose track is WebVTT
            std::string otherFile;  // the first file whose track is not
            std::string overLimit;  // the first WebVTT file whose track does not fit in memory, and why
            bool missing = false;   // a file of the join has no such track
            for (const std::string& entry : fileList)
            {
                const std::string file = unquoteStr(trimStr(entry));
                const std::string ext = strToUpperCase(extractFileExt(file));
                bool vtt = false;
                if (ext == "MP4" || ext == "MOV" || ext == "M4V" || ext == "M4A")
                {
                    const QuietLook quiet;  // the job reads the file itself, and says what it has to of it then
                    MovDemuxer part(m_readManager);
                    part.openFile(entry);
                    // a file without the track: the join is refused for it further on, as before WebVTT was
                    // kept, and nothing is said of the form of the track (it was called one whose track is not
                    // WebVTT, its subtitles kept as SRT text, or another file's track was said to be copied,
                    // before nothing was written)
                    std::map<int32_t, TrackInfo> partTracks;
                    part.getTrackList(partTracks);
                    if (!partTracks.empty() && partTracks.count(pid) == 0)
                    {
                        missing = true;
                        break;
                    }
                    std::vector<uint8_t> partHeader;
                    vtt = part.wvttCopySource(pid, partHeader);
                    if (vtt && vttFile.empty())
                    {
                        vttFile = file;
                        header = std::move(partHeader);
                    }
                    if (vtt && overLimit.empty())
                        if (const std::string why = part.wvttCopyOverLimit(pid); !why.empty())
                            overLimit = "track " + std::to_string(pid) + " of " + file + " is WebVTT and " + why;
                }
                if (!vtt && otherFile.empty())
                    otherFile = file;
            }
            bool copied = !missing && !vttFile.empty();
            if (copied && !otherFile.empty())
            {
                LTRACE(LT_WARN, 2,
                       "Warning: track " << pid << " of " << vttFile << " is WebVTT, and track " << pid << " of "
                                         << otherFile
                                         << " is not. The track of a join has one form, so its subtitles are kept as "
                                            "SRT text.");
                copied = false;
            }
            else if (copied && !overLimit.empty())
            {
                LTRACE(LT_WARN, 2,
                       "Warning: " << overLimit << ", more than keep-text keeps in memory as WebVTT. "
                                   << (fileList.size() > 1 ? "The track of a join has one form, so the subtitles of "
                                                             "all its files are kept as SRT text"
                                                           : "Its subtitles are kept as SRT text")
                                   << ", without their cue settings, identifiers and comments.");
                copied = false;
            }
            if (copied)
            {
                const std::string id = m_matroskaOutput == 2 ? "D_WEBVTT/SUBTITLES" : "S_TEXT/WEBVTT";
                LTRACE(LT_INFO, 2,
                       "Track " << pid << " of " << unquoteStr(fileList[0]) << " is WebVTT"
                                << (m_matroskaOutput ? ", and is copied into the output as " + id + "."
                                                     : ", and is written in that form."));
                if (m_matroskaOutput == 2)
                    header.clear();
                // the header is written as the CodecPrivate or the head of the .vtt file: bytes in it that are not
                // valid UTF-8 are written as U+FFFD, as those of the cues are (WvttCueMerger)
                std::string headerText(header.begin(), header.end());
                if (UtfConverter::makeValidUtf8(headerText))
                {
                    LTRACE(LT_WARN, 2,
                           "Warning: track "
                               << pid << " of " << vttFile
                               << ": its WebVTT header holds bytes that are not valid UTF-8, written as "
                                  "the replacement character U+FFFD. Save the file as UTF-8 to keep every "
                                  "character.");
                    header.assign(headerText.begin(), headerText.end());
                }
                // and one that a reader would not take as WebVTT, or would take a cue from that the track does not
                // have, is made valid, with a warning (WvttCueMerger::validHeader)
                const std::vector<std::string> faults = WvttCueMerger::validHeader(headerText);
                for (const std::string& fault : faults)
                    LTRACE(LT_WARN, 2, "Warning: track " << pid << " of " << vttFile << ": " << fault);
                if (!faults.empty())
                    header.assign(headerText.begin(), headerText.end());
                auto* copyReader =
                    new MatroskaCopyStreamReader(id, std::move(header), {}, m_matroskaOutput == 2 ? 0 : 1);
                copyReader->setTextFileOutput(!m_matroskaOutput);
                copyReader->setEndsAtCut(true);
                codecReader = copyReader;
            }
        }
    }
    // ** TEXT SUBTITLES OF A BLU-RAY GO INTO A MATROSKA OUTPUT AS SRT **, which every player reads. keep-textst keeps
    // them as they are: S_HDMV/TEXTST, its CodecPrivate the dialog style segment, a block for each subtitle.
    if (codec == "S_TEXT/UTF8" && pid >= 0x1800 && pid <= 0x18FF && fileList.size() > 1)
        THROW(ERR_USAGE, "Track " << pid << " of " << unquoteStr(trimStr(fileList[0]))
                                  << " is TextST, whose clips are not joined: each has a time of its own on the "
                                     "playlist. Give one clip on each line. Nothing was written.")
    // The times of an .idx/.sub pair are in its own .idx file, which says nothing of where the pair before it ends: the
    // units of the second pair came at the times of its .sub file, on top of the first, with a word on "fewer times"
    if (fileList.size() > 1)
        for (const std::string& name : fileList)
            if (const std::string file = unquoteStr(trimStr(name)); isVobSubPair(file))
                THROW(ERR_USAGE, file << " is an .idx/.sub pair, and such pairs are not joined: each has times of its "
                                         "own. Give one pair on each line. Nothing was written.")
    if (codecReader == nullptr && m_matroskaOutput == 1 && codec == "S_TEXT/UTF8" && addParams.count("keep-text") &&
        addParams.count("keep-textst") && pid >= 0x1800 && pid <= 0x18FF && !fileList.empty())
    {
        const std::string first = probedJoinFile(fileList);
        const std::string ext = strToUpperCase(extractFileExt(first));
        if (ext == "M2TS" || ext == "MTS" || ext == "TS" || ext == "M2T")
        {
            TSDemuxer probe(m_readManager, "");
            probe.setNoSubtitleWait();  // the style is read from the first block, even where the video is held
            probe.openFile(first);
            std::map<int32_t, TrackInfo> tracks;
            probe.getTrackList(tracks);
            if (probe.isTextStPid(pid))
            {
                DemuxedData data;
                int64_t discarded = 0;
                PIDSet pids;
                pids.insert(pid);
                probe.simpleDemuxBlock(data, pids, discarded);
                const std::vector<uint8_t> style = probe.textStStyle(pid);
                if (!style.empty())
                {
                    LTRACE(LT_INFO, 2,
                           "Track " << pid << " of " << first
                                    << " is TextST, and is copied into the output "
                                       "as it is.");
                    codecReader = new MatroskaCopyStreamReader("S_HDMV/TEXTST", style, {}, 0);
                }
                else
                    LTRACE(LT_WARN, 2,
                           "Warning: track " << pid << " of " << first
                                             << " has no dialog style at its start, which keep-textst needs. "
                                                "It is written as SRT.");
            }
        }
    }
    // ** ISDB CAPTIONS GO INTO A MATROSKA OUTPUT AS THEY ARE. ** S_ARIBSUB: its CodecPrivate the component tag and the
    // data_component_id, a block for each PES, without a duration. No other output has a form for them.
    if (codec == aribCodecInfo.programName)
    {
        if (m_matroskaOutput != 1)
            THROW(ERR_USAGE,
                  "ARIB captions can only go into a Matroska file: a disc, a TS, a WebM file and a demux "
                  "have no form for them. Leave track "
                      << pid << " out, or mux to .mkv. Nothing was written.")
        // in the first file of the join with data whose program map lists the captions (a join whose first file has
        // none is refused by the check of the join's tracks all the same)
        const std::string first = probedJoinFile(fileList);
        int id = -1, tag = -1;
        for (size_t at = joinFileWithData(fileList); id < 0 && at < fileList.size(); ++at)
        {
            const std::string name = unquoteStr(trimStr(fileList[at]));
            if (name != first && (TSDemuxer::isStreamFile(name) || TSDemuxer::isEmptyJoinFile(name)))
            {
                if (TSDemuxer::isStreamFile(name))
                    break;
                continue;
            }
            TSDemuxer probe(m_readManager, "");
            probe.openFile(name);
            std::map<int32_t, TrackInfo> tracks;
            probe.getTrackList(tracks);
            const auto track = tracks.find(pid);
            if (track == tracks.end() || !probe.isAribPid(pid))
                continue;
            id = track->second.m_dataComponentId;
            // A file without a PAT has no PMT to give the component tag of its captions: they get 0x30, the tag of
            // the first caption stream of a service (ARIB TR-B14), which is what such a track nearly always is
            tag = probe.tracksFromPesHeaders() ? 0x30 : track->second.m_componentTag;
        }
        if (id < 0)
            THROW(ERR_SOURCE, "Track " << pid << " of " << first << " holds no ARIB captions. Nothing was written.")
        codecReader = new MatroskaCopyStreamReader(
            aribCodecInfo.programName,
            {static_cast<uint8_t>(tag), static_cast<uint8_t>(id >> 8), static_cast<uint8_t>(id)}, {}, 0);
    }
    // ** DVD SUBTITLES INTO A MATROSKA OUTPUT STAY VOBSUB. ** The sub-pictures of a VOB were drawn again as PGS for
    // every output, where a Matroska output keeps the VobSub of a Matroska source as it is. They go in as S_VOBSUB now,
    // each unit a block, with the .idx text of the colours of the IFO file as its CodecPrivate. WebM has no VobSub.
    // forced-pictures: only the PGS reader picks out the forced pictures, so such a track is drawn as PGS below (a copy
    // kept every picture, without a word)
    if (codecReader == nullptr && (m_matroskaOutput == 1 || m_demuxOutput) && codec == "S_HDMV/PGS" && pid >= 0x20 &&
        pid <= 0x3f && !fileList.empty())
    {
        const std::string first = unquoteStr(trimStr(fileList[0]));
        const std::string ext = strToUpperCase(extractFileExt(first));
        // A demux of a VOB gives what it holds, .idx and .sub; a demux of an .idx/.sub pair gives the pictures, .sup
        const bool dvdSubtitles = ext == "VOB" || ext == "MPG" || ext == "MPEG" || ext == "EVO" ||
                                  (m_matroskaOutput == 1 && isVobSubPair(first));
        if (dvdSubtitles && addParams.count("forced-pictures") > 0)
            LTRACE(LT_INFO, 2,
                   "Track " << pid << " of " << first
                            << " is DVD subtitles: forced-pictures takes their forced pictures alone, so they go into "
                               "the output drawn again as PGS.");
        else if (dvdSubtitles)
        {
            std::string idx = dvdSubtitleIdx(first);
            if (idx.empty())
                idx =
                    "size: 720x480\npalette: 000000, ffffff, 808080, 404040, 000000, ffffff, 808080, 404040, "
                    "000000, ffffff, 808080, 404040, 000000, ffffff, 808080, 404040\n";
            LTRACE(LT_INFO, 2,
                   "Track " << pid << " of " << first
                            << " is DVD subtitles, and goes into the output as "
                               "they are (VobSub).");
            auto* copyReader =
                new MatroskaCopyStreamReader("S_VOBSUB", std::vector<uint8_t>(idx.begin(), idx.end()), {}, 0);
            if (m_demuxOutput)
            {
                std::string lang;
                if (const auto given = addParams.find("lang"); given != addParams.end())
                    lang = given->second;
                else
                    for (const auto& [track, code] : dvdSubtitleTracks(first))
                        if (track == pid)
                            lang = code;
                copyReader->setVobSubFileOutput(lang);
            }
            codecReader = copyReader;
        }
    }
    // ** ASS AND SSA ARE DRAWN WITH LIBASS. ** Drawn as SRT text, a track lost its styles, colours, positions and
    // animations, and its own fonts. libass draws it as the script says, with the fonts attached to the file, and its
    // pictures become PGS as DVD and DVB subtitles do. Without libass, or with ass-as-srt, it is drawn as before.
    if (codecReader == nullptr && codec == "S_TEXT/UTF8" && pid > 0 && !addParams.count("keep-text") &&
        !addParams.count("ass-as-srt") && !SubTrackFilter::isSubTrack(pid))
    {
        const std::string srcExt = strToUpperCase(extractFileExt(unquoteStr(trimStr(fileList[0]))));
        // A Matroska file of any name: an ASS track in a .mka was drawn as plain text without a word
        if (srcExt == "MKV" || srcExt == "MKA" || srcExt == "MKS" || srcExt == "MK3D" || isMemorySourceExt(srcExt))
        {
            MatroskaDemuxer probe(m_readManager);
            probe.openFile(fileList[0]);
            MatroskaDemuxer::CopySource src;
            if (probe.getCopySource(pid, src) && (src.codecId == "S_TEXT/ASS" || src.codecId == "S_TEXT/SSA"))
            {
                ass_render::Drawing drawing;
                if (const auto it = readerParams.find("video-width"); it != readerParams.end())
                    drawing.width = strToInt32(it->second.c_str());
                if (const auto it = readerParams.find("video-height"); it != readerParams.end())
                    drawing.height = strToInt32(it->second.c_str());
                if (const auto it = readerParams.find("fps"); it != readerParams.end())
                    drawing.fps = parseFpsValue(it->second);
                if (const auto it = readerParams.find("fonts-dir"); it != readerParams.end())
                    drawing.fontsDir = unquoteStr(it->second);
                // drawn at the standard size a subtitle of that video has, as an SRT track is: 704x576 is drawn at
                // 720x576, which a disc carries
                const int videoWidth = drawing.width;
                const int videoHeight = drawing.height;
                if (drawing.width > 0 && drawing.height > 0 && drawing.fps > 0)
                {
                    uint16_t w = 0, h = 0;
                    text_subtitles::TextToPGSConverter::enlargeCrop(static_cast<uint16_t>(drawing.width),
                                                                    static_cast<uint16_t>(drawing.height), drawing.fps,
                                                                    &w, &h);
                    drawing.width = w;
                    drawing.height = h;
                }
                std::string why;
                if (drawing.width <= 0 || drawing.height <= 0 || drawing.fps <= 0)
                    ;  // the SRT reader says what is missing
                else if (!ass_render::available(&why))
                    LTRACE(LT_WARN, 2,
                           "Warning: track " << pid << " of " << unquoteStr(fileList[0]) << " is " << src.codecId
                                             << " and is drawn as plain text, without its styles: " << why
                                             << ". libass draws it as the script says (see the documentation).");
                else
                {
                    if (const auto it = readerParams.find("save-srt"); it != readerParams.end())
                    {
                        drawing.saveSrt = unquoteStr(it->second);
                        if (drawing.saveSrt.empty())
                            THROW(ERR_USAGE,
                                  "save-srt needs the name of the SRT file to write, as save-srt=\"name.srt\"")
                        drawing.srtFile = std::make_shared<ass_render::SaveSrtFile>(drawing.saveSrt);
                    }
                    LTRACE(LT_INFO, 2,
                           "Track " << pid << " of " << unquoteStr(fileList[0]) << " is " << src.codecId
                                    << ", and is drawn with libass.");
                    if (videoWidth <= 65535 && videoHeight <= 65535)
                        warnSubtitleCanvas(
                            "the subtitles of track " + std::to_string(pid) + " of " + unquoteStr(fileList[0]),
                            static_cast<uint16_t>(videoWidth), static_cast<uint16_t>(videoHeight), drawing.fps);
                    // A fonts-dir that is not there, as a mistyped name, was passed over without a word
                    if (std::error_code ec;
                        !drawing.fontsDir.empty() && !std::filesystem::is_directory(pathOfFile(drawing.fontsDir), ec))
                        LTRACE(LT_WARN, 2,
                               "Warning: fonts-dir names " << drawing.fontsDir
                                                           << ", which is not a folder. The track is drawn with the "
                                                              "fonts attached to the file and those of the system.");
                    codec = "S_HDMV/PGS";
                    m_containerReader.m_assDrawing[{fileList[0], pid}] = drawing;
                    m_shiftedSubReader.m_assDrawing[{fileList[0], pid}] = drawing;
                }
            }
        }
    }
    if (codecReader == nullptr)
        codecReader = createCodec(codec, readerParams, fileList[0], m_quiet);
    // The reader belongs to the stream once it is added (m_codecInfo). A line refused before that, as a track of a
    // container file without track=, left it behind.
    std::unique_ptr<AbstractStreamReader> readerGuard(codecReader);
    // ar= on H.264, HEVC, VVC and VC-1, which was read for MPEG-2 only (createCodec) and ignored for the others
    // without a word: a Matroska output takes it as the display size, which a player shows over the stream's own
    // shape. MPEG-2 has the shape in its sequence header, which is rewritten; the other codecs have it in headers
    // that are not, so any other output keeps the stream's own shape, and says so.
    if (const auto mpegVideo = dynamic_cast<MPEGStreamReader*>(codecReader);
        mpegVideo && codec != "V_MPEG-2" && addParams.find("ar") != addParams.end())
    {
        const VideoAspectRatio ar = arNameToCode(addParams.find("ar")->second);  // a value it does not know is refused
        if (m_matroskaOutput)
            mpegVideo->setAspectRatio(ar);
        else
            LTRACE(LT_WARN, 2,
                   "Warning: ar= on the line of " << codec
                                                  << " is applied to a Matroska output only. This stream gives its "
                                                     "shape in its own headers, which are kept as they are, so this "
                                                     "output keeps the stream's shape.");
    }
    if (fpsFromPulldown)
        if (auto* mpegReader = dynamic_cast<MPEGStreamReader*>(codecReader))
            mpegReader->setFpsAnnounced();
    // A playlist whose clips are cut to the parts played: the video reader asks where a part begins
    if (anyPart)
        if (auto* mpegReader = dynamic_cast<MPEGStreamReader*>(codecReader))
            mpegReader->setPartStartSource(
                [this, file = fileList[0], pid](const int64_t picture)
                {
                    const auto it = m_containerReader.m_demuxers.find(file);
                    return it != m_containerReader.m_demuxers.end() && it->second.m_demuxer &&
                           it->second.m_demuxer->isPartStartPicture(pid, picture);
                });
    codecReader->setStreamIndex(static_cast<int>(m_codecInfo.size() + 1));
    codecReader->setStreamName(fileList[0]);
    codecReader->setTimeOffset(m_timeOffset);

    if (m_codecInfo.empty())
        codecReader->m_flags |= MediaPacket::PCR_STREAM;

    AbstractReader* dataReader;
    string tmpname = strToLowerCase(fileList[0]);
    tmpname = unquoteStr(trimStr(tmpname));

    // ** A SUBTITLE TRACK WITH A NEGATIVE TIMESHIFT IS READ BY A DEMUXER OF ITS OWN. ** Its packets are due that much
    // before their place in the file, so the file was read ahead for them, holding the video and the sound read on the
    // way in memory, which stops at a quarter of the buffer limit: at 135 Mbit/s that is about 4 s, and with
    // timeshift=-10s the first subtitles came about 5 s after they were due. A demuxer of its own reads the same file
    // for the subtitle track alone and holds nothing else. Only for a single Matroska file or transport stream that
    // another line already reads (whose demuxer gives the title, chapters, attachments and tags of the file).
    int64_t lineShift = 0;
    if (const auto ts = addParams.find("timeshift"); ts != addParams.end())
        parseTimeToTicks(ts->second, "ms", &lineShift);
    // The timeshift of a TextST track, which a playlist's place gives it, goes in where its times are read: a demux
    // writes the times of the SRT text, which a shift of the packets does not reach
    const bool textStShifted = lineShift != 0 && codec == "S_TEXT/UTF8" && pid >= 0x1800 && pid <= 0x18FF &&
                               !fileList.empty() &&
                               (strEndWith(tmpname, ".m2ts") || strEndWith(tmpname, ".mts") ||
                                strEndWith(tmpname, ".ts") || strEndWith(tmpname, ".m2t"));
    if (textStShifted)
    {
        const int64_t ticks = lineShift / (INTERNAL_PTS_FREQ / 90000);
        m_containerReader.m_textStShift[{fileList[0], pid}] = ticks;
        m_shiftedSubReader.m_textStShift[{fileList[0], pid}] = ticks;
        lineShift = 0;
    }
    const bool ownReader = pid > 0 && !SubTrackFilter::isSubTrack(pid) && lineShift < 0 && !codec.empty() &&
                           codec[0] == 'S' && fileList.size() == 1 && listIterator == nullptr && mplsInfoList.empty() &&
                           m_containerReader.m_demuxers.find(fileList[0]) != m_containerReader.m_demuxers.end() &&
                           (strEndWith(tmpname, ".mkv") || strEndWith(tmpname, ".mks") ||
                            strEndWith(tmpname, ".webm") || strEndWith(tmpname, ".ts") ||
                            strEndWith(tmpname, ".m2ts") || strEndWith(tmpname, ".mts") || strEndWith(tmpname, ".m2t"));

    if (strEndWith(tmpname, ".h264") || strEndWith(tmpname, ".264") || strEndWith(tmpname, ".mvc"))
    {
        if (pid)
        {
            dataReader = &m_containerReader;
            codecReader->setSrcContainerType(AbstractStreamReader::ContainerType::ctMultiH264);
            if (listIterator)
                dynamic_cast<ContainerToReaderWrapper*>(dataReader)->setFileIterator(fileList[0].c_str(), listIterator);
        }
        else
        {
            dataReader = m_readManager.getReader(fileList[0].c_str());
        }
    }
    // .m2t and .mpeg belong to their families here as they do in familyOfExt and ContainerToReaderWrapper::openStream:
    // this table and the two in discoverStreams and DetectStreamReader left them out, so such a file was read as a
    // bare stream, or not read at all.
    else if (strEndWith(tmpname, ".ts") || strEndWith(tmpname, ".m2ts") || strEndWith(tmpname, ".mts") ||
             strEndWith(tmpname, ".m2t") || strEndWith(tmpname, ".ssif"))
    {
        if (pid)
            dataReader = ownReader ? &m_shiftedSubReader : &m_containerReader;
        else
            THROW(ERR_INVALID_CODEC_FORMAT, "For streams inside TS/M2TS container need track parameter.")
        if (listIterator)
            dynamic_cast<ContainerToReaderWrapper*>(dataReader)->setFileIterator(fileList[0].c_str(), listIterator);
        if (strEndWith(tmpname, ".ts") || strEndWith(tmpname, ".m2t"))
            codecReader->setSrcContainerType(AbstractStreamReader::ContainerType::ctTS);
        else
            codecReader->setSrcContainerType(AbstractStreamReader::ContainerType::ctM2TS);
    }
    else if (isVobSubPair(unquoteStr(trimStr(fileList[0]))) || strEndWith(tmpname, ".vob") ||
             strEndWith(tmpname, ".evo") || strEndWith(tmpname, ".mpg") || strEndWith(tmpname, ".mpeg"))
    {
        if (pid)
            dataReader = &m_containerReader;
        else
            THROW(ERR_INVALID_CODEC_FORMAT, "For streams inside MPG/VOB/EVO container need track parameter.")
        if (listIterator)
            dynamic_cast<ContainerToReaderWrapper*>(dataReader)->setFileIterator(fileList[0].c_str(), listIterator);
        if (strEndWith(tmpname, ".evo") || strEndWith(tmpname, ".evo\""))
            codecReader->setSrcContainerType(AbstractStreamReader::ContainerType::ctEVOB);
        else
            codecReader->setSrcContainerType(AbstractStreamReader::ContainerType::ctVOB);
    }
    else if (strEndWith(tmpname, ".mkv") || strEndWith(tmpname, ".mka") || strEndWith(tmpname, ".mks") ||
             strEndWith(tmpname, ".mk3d") || strEndWith(tmpname, ".webm") || assFile)
    {
        if (pid)
            dataReader = ownReader ? &m_shiftedSubReader : &m_containerReader;
        else
            THROW(ERR_INVALID_CODEC_FORMAT,
                  (addParams.count("track") ? std::string("track=0 is not a track: the tracks of a Matroska file are "
                                                          "numbered from 1. List the file to see them.")
                                            : std::string("A track of a Matroska file needs track= on its line, "
                                                          "such as track=2. List the file to see its tracks.")))
        if (listIterator)
            dynamic_cast<ContainerToReaderWrapper*>(dataReader)->setFileIterator(fileList[0].c_str(), listIterator);
        codecReader->setSrcContainerType(AbstractStreamReader::ContainerType::ctMKV);
    }
    else if (strEndWith(tmpname, ".mov") || strEndWith(tmpname, ".mp4") || strEndWith(tmpname, ".m4v") ||
             strEndWith(tmpname, ".m4a"))
    {
        if (pid)
            dataReader = &m_containerReader;
        else
            THROW(ERR_INVALID_CODEC_FORMAT, "For streams inside MOV/MP4 container need track parameter.")
        if (listIterator)
            dynamic_cast<ContainerToReaderWrapper*>(dataReader)->setFileIterator(fileList[0].c_str(), listIterator);
        codecReader->setSrcContainerType(AbstractStreamReader::ContainerType::ctMOV);
    }
    else
    {
        // Opus, Vorbis, ALAC, MPEG-4 Part 2 and ProRes are read from a container only: their readers take the packets
        // a container gives them. A file of its own, as an Ogg Opus file, was read all the same: any four bytes were
        // taken for the length of a packet, and the mux of the noise that made was said to be successful.
        if (codec == "A_OPUS" || codec == "A_VORBIS" || codec == "A_ALAC" || codec == "A_WAVPACK4" ||
            codec == "V_MPEG4/ISO/ASP" || codec == "V_PRORES")
        {
            THROW(ERR_INVALID_CODEC_FORMAT, codec << " is read from a Matroska, WebM, MP4 or MOV file or a transport "
                                                     "stream only, and "
                                                  << unquoteStr(trimStr(fileList[0]))
                                                  << " is none of them. An Ogg file is not read.")
        }
        dataReader = m_readManager.getReader(fileList[0].c_str());
        if (strStartWith(codec, "A_"))
            m_containerReader.m_untimedSound = true;
    }
    if (dataReader == nullptr)
        THROW(ERR_INVALID_CODEC_FORMAT, "This version do not support multicast or other network steams for muxing")
    if (auto* av1 = dynamic_cast<AV1StreamReader*>(codecReader); av1 && pid > 0 && !SubTrackFilter::isSubTrack(pid))
        av1->setDeclaredAv1(containerDeclaresAv1(unquoteStr(trimStr(fileList[0])), pid));

    m_codecInfo.emplace_back(dataReader, codecReader, fileList[0], codecStreamName, pid, isSubStream);
    readerGuard.release();
    m_codecInfo.back().m_sourceFiles = fileList;
    if (listIterator)
    {
        auto fileReader = dynamic_cast<BufferedFileReader*>(dataReader);
        if (fileReader)
            fileReader->setFileIterator(listIterator, m_codecInfo.rbegin()->m_readerID);
    }

    StreamInfo& streamInfo = *m_codecInfo.rbegin();
    const bool coreAlone = addParams.count("down-to-ac3") != 0;
    const bool unitsAlone = !coreAlone && addParams.count("drop-ac3-core") != 0 && (m_matroskaOutput || m_demuxOutput);
    if (dataReader == &m_containerReader && codec == "A_AC3" && (coreAlone || unitsAlone))
        if (const auto it = m_containerReader.m_demuxers.find(fileList[0]);
            it != m_containerReader.m_demuxers.end() && it->second.m_demuxer)
            it->second.m_demuxer->setTrueHdKept(pid, !unitsAlone, !coreAlone);
    // The track's own UID in its source, for the tags that source has about it. Its header has been read by now, and
    // asking reads nothing else. A sub-track is half of a track the output writes as one, or two of: it gets none.
    if ((dataReader == &m_containerReader || dataReader == &m_shiftedSubReader) && pid > 0 &&
        !SubTrackFilter::isSubTrack(pid))
        if (const auto it = m_containerReader.m_demuxers.find(fileList[0]);
            it != m_containerReader.m_demuxers.end() && it->second.m_demuxer)
            streamInfo.m_srcTrackUid = it->second.m_demuxer->getTrackUid(pid);
    // A video or audio track of a Matroska output keeps the BlockAdditions of its frames: asked for before anything of
    // the file is read, so that none is missed and none is kept for a track nobody muxes
    // Of a join, the header of each file is asked in turn until one declares them: a join of a VP9 file without alpha
    // and then one with alpha lost the alpha of the second, its BlockAdditions and its AlphaMode, as the track's header
    // is written from the first file. The track gets the declaration and the AlphaMode of the first file that has them;
    // the blocks of a file without them have none, as RFC 9559 allows (AlphaMode, BlockAdditions).
    std::string joinAlphaMode;
    if (m_matroskaOutput && dataReader == &m_containerReader && pid > 0 && !SubTrackFilter::isSubTrack(pid) &&
        (codec[0] == 'V' || codec[0] == 'A'))
        if (const auto it = m_containerReader.m_demuxers.find(fileList[0]);
            it != m_containerReader.m_demuxers.end() && it->second.m_demuxer)
        {
            uint64_t maxId = 0;
            std::vector<std::vector<uint8_t>> mappings;
            // the first file's header declares them
            bool declared = it->second.m_demuxer->getBlockAdditionInfo(pid, maxId, mappings);
            auto* const mkvJoin = dynamic_cast<MatroskaDemuxer*>(it->second.m_demuxer);
            for (size_t i = 1; i < fileList.size() && !declared && mkvJoin; ++i)
            {
                const std::string file = unquoteStr(trimStr(fileList[i]));
                const std::string ext = strToUpperCase(extractFileExt(file));
                if (ext != "MKV" && ext != "MKA" && ext != "MKS" && ext != "MK3D" && ext != "WEBM" &&
                    !isMemorySourceExt(ext))
                    continue;
                MatroskaDemuxer probe(m_readManager);
                probe.openFile(file);
                if (!probe.getBlockAdditionInfo(pid, maxId, mappings))
                    continue;
                mkvJoin->declareBlockAdditions(pid, maxId, mappings);
                declared = true;
                std::map<int32_t, TrackInfo> trackList;
                probe.getTrackList(trackList);
                if (const auto t = trackList.find(pid); t != trackList.end())
                    if (const auto mode = t->second.m_srcParams.find("srcalphamode");
                        mode != t->second.m_srcParams.end())
                        joinAlphaMode = mode->second;
            }
            if (declared)
                it->second.m_demuxer->keepBlockAdditions(pid);
        }
    streamInfo.m_codec = codec;
    streamInfo.m_addParams = addParams;
    if (!joinAlphaMode.empty() && addParams.find("srcalphamode") == addParams.end())
        streamInfo.m_addParams["srcalphamode"] = joinAlphaMode;
    int streamIndex = codecReader->getStreamIndex();

    // If the codec is a video stream reader with no manually specified FPS,
    // try to get the FPS from the container (e.g. MKV default_duration, MOV timescale)
    if (addParams.find("fps") == addParams.end())
    {
        auto mpegReader = dynamic_cast<MPEGStreamReader*>(codecReader);
        if (mpegReader && mpegReader->getFPS() == 0.0 && dataReader == &m_containerReader)
        {
            auto demuxerIt = m_containerReader.m_demuxers.find(fileList[0]);
            if (demuxerIt != m_containerReader.m_demuxers.end() && demuxerIt->second.m_demuxer)
            {
                const double containerFps = correctFps(demuxerIt->second.m_demuxer->getTrackFps(pid));
                if (containerFps > 0.0)
                    mpegReader->setContainerFPS(containerFps);
            }
            // Whether that rate is constant: asked from the demuxer of the file only when the reader would write it
            // into a demuxed stream that states no rate
            mpegReader->setRateConstantSource(
                [this, file = fileList[0], pid]
                {
                    const auto it = m_containerReader.m_demuxers.find(file);
                    return it != m_containerReader.m_demuxers.end() && it->second.m_demuxer &&
                           rateIsConstant(*it->second.m_demuxer, pid);
                });
            // For a stream that turns out to name no rate either: the times of its packets, asked from the demuxer of
            // the file when it is needed, not before
            const int packetPid = SubTrackFilter::isSubTrack(pid) ? pid >> 16 : pid;
            mpegReader->setPacketFpsSource(
                [this, file = fileList[0], packetPid](const bool fieldCoded)
                {
                    const auto it = m_containerReader.m_demuxers.find(file);
                    return it != m_containerReader.m_demuxers.end() && it->second.m_demuxer
                               ? it->second.m_demuxer->getTrackPacketFps(packetPid, fieldCoded)
                               : 0.0;
                });
        }
    }
    // fps= of the line: the rate the reader times the pictures at, for the demuxer (setLineFps)
    else if (const auto* mpegReader = dynamic_cast<MPEGStreamReader*>(codecReader);
             mpegReader && mpegReader->getFPS() > 0.0 && dataReader == &m_containerReader)
    {
        if (const auto demuxerIt = m_containerReader.m_demuxers.find(fileList[0]);
            demuxerIt != m_containerReader.m_demuxers.end() && demuxerIt->second.m_demuxer)
            demuxerIt->second.m_demuxer->setLineFps(pid, mpegReader->getFPS());
    }

    // fields for SS PG stream
    auto pgStream = dynamic_cast<PGSStreamReader*>(codecReader);
    if (pgStream)
    {
        pgStream->isSSPG = isSSPG;
        pgStream->ssPGOffset = ssPGOffset;
        pgStream->leftEyeSubStreamIdx = leftEyeSubStreamIdx;
        pgStream->rightEyeSubStreamIdx = rightEyeSubStreamIdx;
        for (int a = 0; a < 2; ++a)
        {
            pgStream->alignedSubStreamIdx[a] = alignedSubStreamIdx[a];
            pgStream->alignedOffset[a] = alignedOffset[a];
        }
        // A .sup file: its segments carry the "PG" marker that the reader checks and finds its way back on.
        if (strEndWith(tmpname, ".sup"))
            pgStream->setSrcContainerType(AbstractStreamReader::ContainerType::ctSUP);
    }
    if (auto* igStream = dynamic_cast<IGStreamReader*>(codecReader))
        igStream->setFileTimes(igTimes);
    //

    auto itr = addParams.find("timeshift");
    bool timeShiftGiven = itr != addParams.end();  // by the meta or by the file name: the source's start is not used
    if (itr != addParams.end())
    {
        // A number without a unit is in ms. "500us" used to be 500 s, "2S" 2 ms, a fraction was cut off and a value
        // over 1742.9 s ran over 64 bits.
        int64_t value = 0;
        if (!parseTimeToTicks(itr->second, "ms", &value))
            THROW(ERR_USAGE, "timeshift=" << itr->second
                                          << " is not a time. Write a number followed by ns, us, ms or s, such as "
                                             "-120ms or 1.5s; a number alone is in ms.")
        if (textStShifted)
            value = 0;  // in its times already
        streamInfo.m_timeShift = value;
        if (value > 0)
            streamInfo.m_lastDTS = value;
    }
    else if (!fileList.empty())
    {
        // No explicit timeshift, so fall back to a delay recorded in the file name by a
        // previous demux (or by eac3to, which uses the same convention). An explicit
        // timeshift always wins, because this is the else branch of the test above.
        const int64_t delayMs = delayFromFileName(fileList[0]);
        if (delayMs != 0)
        {
            const int64_t value = delayMs * INTERNAL_PTS_FREQ / 1000;
            streamInfo.m_timeShift = value;
            if (value > 0)
                streamInfo.m_lastDTS = value;
            timeShiftGiven = true;
            LTRACE(LT_INFO, 2,
                   "Applying delay " << delayMs << " ms taken from the file name " << unquoteStr(trimStr(fileList[0])));
        }
    }
    // save-srt writes the subtitles at the times of their pictures, which the timeshift moves
    if (streamInfo.m_timeShift != 0)
    {
        const int64_t shiftMs =
            llround(static_cast<double>(streamInfo.m_timeShift) * 1000.0 / static_cast<double>(INTERNAL_PTS_FREQ));
        if (auto* srtReader = dynamic_cast<SRTStreamReader*>(codecReader))
            srtReader->setSaveSrtShiftMs(shiftMs);
        if (const auto ass = m_containerReader.m_assDrawing.find({fileList[0], pid});
            ass != m_containerReader.m_assDrawing.end() && ass->second.srtFile)
            ass->second.srtFile->setShiftMs(shiftMs);
    }

    // A subtitle track whose file name says "forced" is the forced track. A Blu-ray has no
    // per track attribute for this: the only thing a disc carries is the navigation command
    // saying which subtitle a player selects at startup and whether it shows just the forced
    // elements of it, which is what default=forced writes. The tools that split the forced
    // pictures into a file of their own put the word in the name, so that is where it comes
    // from, exactly as the language and the delay do.
    //
    // An explicit default= always wins, because that is the user saying it outright. An IG track is no subtitle.
    const bool subtitleLine = !codec.empty() && codec[0] == 'S' && codec != "S_HDMV/IGS";
    if (subtitleLine && addParams.find("default") == addParams.end() && !fileList.empty() &&
        isForcedSubtitleName(fileList[0]))
    {
        streamInfo.m_addParams["default"] = "forced";
        streamInfo.m_addParams["defaultfromname"] = "";  // given way to a default= on another subtitle line
        LTRACE(
            LT_INFO, 2,
            "Marking this subtitle as the forced track, taken from the file name " << unquoteStr(trimStr(fileList[0])));
    }
    // With default= given, the name still says what the track is: a Matroska output marks it forced (FlagForced)
    // unless forced= says otherwise. The window writes default=all for the subtitle chosen as the default one, and
    // a forced file chosen so lost its flag.
    else if (subtitleLine && addParams.find("forced") == addParams.end() && !fileList.empty() &&
             isForcedSubtitleName(fileList[0]))
        streamInfo.m_addParams["forced"] = "";

    itr = addParams.find("lang");
    if (itr != addParams.end())
    {
        // The value goes into the 3 byte language field of a transport stream, the Language element of a Matroska
        // file and the name of a demuxed file, and was taken as written: a TS kept its first three characters without
        // a word, a demux tried to make a file name of it, and a long one overran a buffer in the Matroska output. So
        // it has to be three letters, as the help has always said. lang= with nothing after it stays allowed: it
        // leaves the track without a language.
        //
        // Or a BCP 47 tag (de, pt-BR, zh-Hant-TW), as a Matroska file names a language. The track then gets the
        // ISO 639-2 code the tag stands for, in the form --lang-codes asks for, which is what a disc, a transport
        // stream and a demuxed file name carry; a Matroska output writes the tag itself as well.
        if (!itr->second.empty() && !isLangCodeForMeta(itr->second))
        {
            const std::string& value = itr->second;
            const std::string code = isBcp47Tag(value) ? iso639FromBcp47(value) : std::string();
            if (code.empty())
            {
                const std::string shown =
                    value.size() <= 40 ? value
                                       : value.substr(0, 40) + "... (" + std::to_string(value.size()) + " characters)";
                THROW(ERR_USAGE, "lang=" << shown << " on the line of " << codec
                                         << " is not a language code. lang= takes three letters, an ISO 639-2 code "
                                            "such as eng, ger or deu, or a BCP 47 tag such as en, de-CH or pt-BR; "
                                            "lang=und marks an undetermined language, and lang= with nothing after "
                                            "it leaves the track without one.")
            }
            streamInfo.m_lang = applyLangCodeStyle(code);
            streamInfo.m_langBCP47 = value;
            streamInfo.m_addParams["lang"] = streamInfo.m_lang;
            streamInfo.m_addParams["langbcp47"] = value;
        }
        else
        {
            // in lower case, as the language field of a disc, a transport stream and Matroska is: lang=ENG was
            // written as ENG
            streamInfo.m_lang = strToLowerCase(itr->second);
            streamInfo.m_addParams["lang"] = streamInfo.m_lang;
        }
    }
    else if (dataReader != &m_containerReader && !fileList.empty() && !langFromFileName(fileList[0]).empty())
    {
        // A raw elementary stream has nowhere to carry its language, so the file name is the only
        // place it can be, and that is where a demux puts it: ours writes "...track_4352_eng.ac3",
        // and the same convention is what people ask for after demuxing elsewhere. Read alongside
        // the delay, which has been taken from the file name in the same way for a long time.
        //
        // Only the last token before the extension, and only if it really is an ISO 639-2 code, so
        // a name that merely contains three such letters is not mistaken for a tagged one.
        streamInfo.m_lang = langFromFileName(fileList[0]);
        streamInfo.m_langFromName = true;
        // ** THE LINE NAMES ITS FILE. ** Two raw tracks named ..._eng printed two lines alike, which looked like one
        // line said twice, and did not say which track each was about (#77)
        LTRACE(LT_INFO, 2,
               "Applying language " << streamInfo.m_lang << " taken from the file name "
                                    << unquoteStr(trimStr(fileList[0])));
    }
    int64_t mergeAc3StartNs = 0;  // where the AC-3 track of merge-ac3-track starts against the TrueHD track
    if (dataReader == &m_containerReader)
    {
        // Ask the container about the track, exactly as the FPS block above asks it for a frame rate: its language
        // where the meta gave no lang=, and, whatever the meta says, what only the Matroska muxer reads. Those used to
        // be asked only without a lang=, so a lang= on the line dropped the source's default flag as well.
        //
        // A track that was tagged "deu" in its source used to come out untagged: the language was parsed and printed
        // but never reached a muxer. It is deliberately NOT written into addParams["lang"]: SingleFileMuxer builds
        // demuxed file names from that key, so filling it would silently rename every file a --demux produces.
        // muxerManager passes this field on under its own key instead.
        //
        // ONLY for a single file, and that restriction is load bearing. getTrackList CONSUMES the
        // buffered reader, reading until it has every PMT. With one file that costs nothing, the
        // muxing read is a separate pass and the produced bytes are provably unchanged. With a
        // JOINED track, "a"+"b", the files share one FileListIterator, so consuming the reader
        // here walks it past the first file and that file's picture never reaches the mux, while
        // the log still says "Mux successful complete". A first file smaller than one read block
        // vanished completely. Asking the container is not worth silently dropping a reel, and an
        // explicit lang= still works on joined tracks.
        //
        // A join of Matroska files is asked through a reader of its own on the first file, which reads that file's
        // header and nothing of the join's stream. Not asked, a joined track lost its language, and a joined 3D file
        // whose base view is the right eye was written with the eyes swapped (StereoMode 13 in place of 14).
        AbstractDemuxer* factsDemuxer = nullptr;
        std::unique_ptr<AbstractDemuxer> joinProbe;
        if (fileList.size() == 1 && !anyPart)
        {
            if (const auto demuxerIt = m_containerReader.m_demuxers.find(fileList[0]);
                demuxerIt != m_containerReader.m_demuxers.end())
                factsDemuxer = demuxerIt->second.m_demuxer;
        }
        else if (fileList.size() > 1)
        {
            const std::string first = unquoteStr(trimStr(fileList[0]));
            const std::string ext = strToUpperCase(extractFileExt(first));
            if (ext == "MKV" || ext == "MKA" || ext == "MKS" || ext == "MK3D" || ext == "WEBM" ||
                isMemorySourceExt(ext))
            {
                joinProbe = std::make_unique<MatroskaDemuxer>(m_readManager);
                joinProbe->openFile(first);
                factsDemuxer = joinProbe.get();
            }
        }
        if (factsDemuxer)
        {
            std::map<int32_t, TrackInfo> trackList;
            factsDemuxer->getTrackList(trackList);
            // Each track's start against the first video track (srcstartdelay), of the AC-3 track merged into this
            // TrueHD track by merge-ac3-track as of the TrueHD track itself (TrueHDAC3MergeReader::setCoreStart)
            if (const auto merge = addParams.find("merge-ac3-track");
                merge != addParams.end() && !merge->second.empty())
            {
                const auto listed = [&](const int32_t id)
                {
                    const auto t = trackList.find(id);
                    return t != trackList.end() && t->second.m_srcParams.count("srcstartdelay") > 0;
                };
                const auto startOf = [&](const int32_t id) -> int64_t
                {
                    if (!listed(id))
                        return 0;
                    return strtoll(trackList.at(id).m_srcParams.at("srcstartdelay").c_str(), nullptr, 10);
                };
                const int32_t ac3Track = strToInt32(merge->second.c_str());
                mergeAc3StartNs = startOf(ac3Track) - startOf(pid);
                // Neither start listed: both start with the video, or the file has none and lists no start at all. A
                // TrueHD and AC-3 file without video gave the core the TrueHD's start, 500 ms early for one 500 ms
                // after it; the two first blocks give the distance in either case.
                if (!listed(ac3Track) && !listed(pid))
                    if (const auto* mkv = dynamic_cast<MatroskaDemuxer*>(factsDemuxer))
                        mkv->trackStartAgainstNano(ac3Track, pid, mergeAc3StartNs);
            }
            // A line naming a track the file does not have, or one its reader leaves out, made an empty output: the
            // job went on, said it was successful, and warned that the codec on the line was not the codec of the
            // track. It stops here, before anything is written. Only for Matroska and MP4, whose headers list every
            // track; a transport or program stream is listed from its first part only, and a track may start later.
            AbstractDemuxer* const fileDemuxer = factsDemuxer;
            if (pid > 0 && !SubTrackFilter::isSubTrack(pid) && !trackList.empty() &&
                (dynamic_cast<MatroskaDemuxer*>(fileDemuxer) || dynamic_cast<MovDemuxer*>(fileDemuxer)))
            {
                const auto named = trackList.find(pid);
                if (named == trackList.end())
                {
                    std::string tracks;
                    for (const auto& [id, info] : trackList)
                        tracks += (tracks.empty() ? "" : ", ") + std::to_string(id);
                    THROW(ERR_USAGE, unquoteStr(fileList[0]) << " has no track " << pid << " (its tracks are " << tracks
                                                             << "). Nothing was written.")
                }
                if (const auto why = named->second.m_srcParams.find("srcleftout");
                    why != named->second.m_srcParams.end())
                    THROW(ERR_SOURCE, "Track " << pid << " of " << unquoteStr(fileList[0])
                                               << " cannot be read: " << why->second << ". Nothing was written.")
            }
            // A transport stream lists from its first part, but what its PMT rules out is ruled out for every part
            if (pid > 0 && !SubTrackFilter::isSubTrack(pid) && dynamic_cast<TSDemuxer*>(fileDemuxer))
                if (const auto named = trackList.find(pid); named != trackList.end())
                    if (const auto why = named->second.m_srcParams.find("srcleftout");
                        why != named->second.m_srcParams.end())
                        THROW(ERR_SOURCE, "Track " << pid << " of " << unquoteStr(fileList[0])
                                                   << " cannot be read: " << why->second << ". Nothing was written.")
            // A 3D track is taken by its views (subTrack=), under a number of its own: of its source track only the
            // base view's eye is carried over, for the disc's playlist and a Matroska output's StereoMode
            if (SubTrackFilter::isSubTrack(pid))
                if (const auto base = trackList.find(pid >> 16); base != trackList.end())
                    if (const auto eye = base->second.m_srcParams.find("srcrighteye");
                        eye != base->second.m_srcParams.end() && addParams.find("srcrighteye") == addParams.end())
                        streamInfo.m_addParams["srcrighteye"] = eye->second;
            if (const auto trackIt = trackList.find(pid); trackIt != trackList.end())
            {
                // TrueHD from a Matroska file has no AC-3 core: Matroska keeps the two apart. A line that takes it as
                // A_AC3, to keep the core with down-to-ac3, ran through and ended with "produced no frames at all",
                // which said only that the codec on the line was wrong. It is said what the track is, and which
                // tracks of the file are AC-3.
                if (const auto id = trackIt->second.m_srcParams.find("srccodecid");
                    codecName == "A_AC3" && id != trackIt->second.m_srcParams.end() && id->second == kCodecA_TRUEHD)
                {
                    std::string ac3;
                    for (const auto& [other, info] : trackList)
                        if (const auto oid = info.m_srcParams.find("srccodecid");
                            oid != info.m_srcParams.end() &&
                            (oid->second == kCodecA_AC3 || oid->second == kCodecA_EAC3))
                            ac3 += (ac3.empty() ? "" : ", ") + std::to_string(other);
                    if (const auto last = ac3.rfind(", "); last != std::string::npos)
                        ac3.replace(last, 2, " and ");
                    THROW(ERR_SOURCE, "Track " << pid << " of " << unquoteStr(fileList[0])
                                               << " is TrueHD without an AC-3 core, so there is no AC-3 to take from "
                                                  "it: in a Matroska file an AC-3 core is "
                                                  "a track of its own, and tsMuxeR does not encode sound. "
                                               << (ac3.empty() ? std::string("The file has no AC-3 track. ")
                                                               : (ac3.find(" and ") == std::string::npos
                                                                      ? "The AC-3 track of the file is "
                                                                      : "The AC-3 tracks of the file are ") +
                                                                     ac3 + ": take one of them on an A_AC3 line. ")
                                               << "To keep the TrueHD, mux it as A_MLP. Nothing was written.")
                }
                // An encrypted track cannot be read without its key, which no file carries (RFC 9559, 14). Its blocks
                // were muxed as they stand, and the output held noise in place of the track.
                if (trackIt->second.m_srcParams.count("encrypted"))
                    THROW(ERR_SOURCE, "Track " << pid << " of " << unquoteStr(fileList[0])
                                               << " is encrypted (Matroska ContentEncryption). tsMuxeR cannot "
                                                  "decrypt it; leave the track out of the meta file.")
                if (addParams.find("lang") == addParams.end())
                {
                    streamInfo.m_lang = trackIt->second.m_lang;
                    streamInfo.m_langBCP47 = trackIt->second.m_langBCP47;
                }
                // Under their own keys, which only the Matroska muxer reads, and never over what the meta says. Of a
                // join, the padding at the end is the last file's, which the Opus part below takes from each file.
                for (const auto& [key, value] : trackIt->second.m_srcParams)
                    if (addParams.find(key) == addParams.end() && (!joinProbe || key != "srcendpadding"))
                        streamInfo.m_addParams[key] = value;
                if (auto* pgStream = dynamic_cast<PGSStreamReader*>(codecReader))
                    pgStream->setRateGuessed(trackIt->second.m_srcParams.count("srcpgsrate") > 0);

                // The source's own default flag, under a key only the Matroska muxer reads. It was
                // parsed and thrown away, so a remux replaced the source's choice with "the first
                // track of each type". Not written as "default": that key also drives the disc
                // navigation commands, and filling it would start selecting a default audio or
                // subtitle on discs remuxed from a Matroska, which nobody asked for.
                if (addParams.find("default") == addParams.end() && trackIt->second.m_defaultFlag >= 0)
                    streamInfo.m_addParams["srcdefault"] = trackIt->second.m_defaultFlag ? "1" : "0";
            }
        }
        // The sub-pictures of a DVD have their language outside the stream, in the IFO file or the .idx, where the
        // listing finds it. Asked of the stream, a line without lang= came out with no language in a Matroska file, in
        // a transport stream and on a disc. Not written into addParams["lang"], for the reason given above.
        if (pid >= 0x20 && pid <= 0x3f && streamInfo.m_lang.empty() && addParams.find("lang") == addParams.end() &&
            !fileList.empty())
        {
            const std::string first = unquoteStr(trimStr(fileList[0]));
            const std::string ext = strToUpperCase(extractFileExt(first));
            if (ext == "VOB" || ext == "MPG" || ext == "MPEG" || ext == "EVO" || isVobSubPair(first))
                for (const auto& [track, code] : dvdSubtitleTracks(first))
                    if (track == pid)
                        streamInfo.m_lang = iso639FromBcp47(code);
        }
    }
    // The language the clip information file of a disc clip gives the stream, which the listing shows
    const auto takeClipInfoLang = [&](const char* why)
    {
        // by the name as it was given: a second read has "./" in its name, which the walk up the folders trips on
        const std::string read = unquoteStr(trimStr(fileList[0]));
        const std::string m2ts = m_secondReads.count(read) > 0 ? nameAlias::resolve(read) : read;
        const std::string clpiFileName =
            findBluRayFile(extractFileDir(m2ts), "CLIPINF", extractFileName(m2ts) + ".clpi");
        CLPIParser clpi;
        if (!clpiFileName.empty() && clpi.parse(clpiFileName.c_str()))
            if (const auto it = clpi.m_streamInfo.find(pid); it != clpi.m_streamInfo.end())
            {
                const std::string clpiLang = applyLangCodeStyle(it->second.language_code);
                if (isLanguageCode(clpiLang) && clpiLang != "und" && clpiLang != streamInfo.m_lang)
                {
                    LTRACE(LT_INFO, 2,
                           "Language for track " << pid << " taken from the clip information, " << clpiLang << why);
                    streamInfo.m_lang = clpiLang;
                }
            }
    };
    // A playlist source: the language the playlist gives the stream, as the listing shows it. The mux took the clip's,
    // so a disc whose playlist and clip disagree was listed in one language and muxed in the other.
    if (!mplsInfoList.empty() && pid > 0)
    {
        const bool langGiven = addParams.find("lang") != addParams.end();
        const MPLSStreamInfo fromPlaylist = mplsInfoList[0].getStreamByPID(pid);
        // Only a language code: three spaces in the playlist were written as the language of the TS, the Matroska
        // track and the clip info
        const std::string lang = fromPlaylist.streamPID ? applyLangCodeStyle(fromPlaylist.language_code) : "";
        if (!langGiven && isLanguageCode(lang) && lang != "und" && lang != streamInfo.m_lang)
        {
            LTRACE(LT_INFO, 2, "Language for track " << pid << " taken from the playlist, " << lang << ".");
            streamInfo.m_lang = lang;
        }
        // Where the playlist gives none, the listing shows the language of the clip information file, and the mux
        // now takes that one too. A stream the playlist does not declare was listed as English and muxed without a
        // language (00 00 00 in a disc's playlist, und in Matroska).
        else if (!langGiven && !(isLanguageCode(lang) && lang != "und") && !SubTrackFilter::isSubTrack(pid))
            takeClipInfoLang(": the playlist gives none.");
        if (auto* pgStream = dynamic_cast<PGSStreamReader*>(codecReader); pgStream && fromPlaylist.streamPID)
        {
            // A 3D playlist names the offset sequence each subtitle is placed by, and the listing shows it
            // (3d-plane:). The mux took it from 3d-plane= alone, so a meta written by hand or by a script made the
            // subtitles of a 3D disc sit at the depth of the screen, without a word. 3d-plane= still wins.
            if (fromPlaylist.offsetId != 0xff && addParams.find("3d-plane") == addParams.end())
            {
                pgStream->setOffsetId(fromPlaylist.offsetId);
                LTRACE(LT_INFO, 2,
                       "3D offset for track " << pid << " taken from the playlist, 3d-plane="
                                              << static_cast<int>(fromPlaylist.offsetId) << ".");
            }
            if (fromPlaylist.isPiP)
            {
                pgStream->isPiP = true;
                streamInfo.m_addParams["srcpip"] = "1";
                LTRACE(LT_INFO, 2,
                       "Track " << pid
                                << " is a picture-in-picture subtitle of the playlist. A disc gets it in the "
                                   "picture-in-picture list, with the picture-in-picture video.");
            }
        }
    }
    // A clip of a disc named on its own: the listing shows the language of its clip information file, and the mux now
    // takes it too. A disc clip need not name the language in the clip itself (one tsMuxeR wrote does not), so its
    // subtitles went into a Matroska file as und while the listing gave their language.
    // ** AND SO DOES THE .SSIF FILE OF A 3D CLIP. ** The listing took the language of the clip information for an .ssif
    // file too, the mux only for .m2ts and .mts: the same track was listed as deu and muxed as und.
    else if (pid > 0 && !SubTrackFilter::isSubTrack(pid) && addParams.find("lang") == addParams.end())
    {
        const std::string ext = strToLowerCase(extractFileExt(unquoteStr(trimStr(fileList[0]))));
        if (ext == "m2ts" || ext == "mts" || ext == "ssif")
            takeClipInfoLang(".");
    }
    // A join: every Matroska, MP4 or transport stream file of it is asked whether it has the track, as a single file
    // is above. A join naming a track the files do not have was not checked, and made an empty output; a transport
    // stream without the PID was not asked at all, and its part of the join was left out without a word. The track
    // must also be of the same kind in every file of the same container: a file whose track of that number is a
    // subtitle was read as the AC-3 of the line, with "bad frame" for each packet, and the job said it had succeeded.
    // The clips of a playlist are not asked: a clip without the track, as a short logo without sound before the
    // film, is part of how a disc is made, and the track starts after it.
    if (fileList.size() > 1 && pid > 0 && !SubTrackFilter::isSubTrack(pid) && mplsInfoList.empty())
    {
        std::map<std::string, int> firstKind;  // per kind of container: the type of the track in its first file
        for (const auto& name : fileList)
        {
            const std::string file = unquoteStr(trimStr(name));
            const std::string ext = strToUpperCase(extractFileExt(file));
            std::unique_ptr<AbstractDemuxer> probe;
            std::string container;
            if (ext == "MKV" || ext == "MKA" || ext == "MKS" || ext == "MK3D" || ext == "WEBM" ||
                isMemorySourceExt(ext))
            {
                probe = std::make_unique<MatroskaDemuxer>(m_readManager);
                container = "MKV";
            }
            else if (ext == "MP4" || ext == "M4A" || ext == "M4V" || ext == "MOV")
            {
                probe = std::make_unique<MovDemuxer>(m_readManager);
                container = "MP4";
            }
            else if (ext == "TS" || ext == "M2TS" || ext == "MTS" || ext == "M2T")
            {
                probe = std::make_unique<TSDemuxer>(m_readManager, "");
                container = "TS";
            }
            else
                continue;
            probe->openFile(file);
            std::map<int32_t, TrackInfo> tracks;
            probe->getTrackList(tracks);
            if (tracks.empty())
                continue;
            const auto found = tracks.find(pid);
            if (found == tracks.end())
            {
                std::string list;
                for (const auto& [id, info] : tracks) list += (list.empty() ? "" : ", ") + std::to_string(id);
                THROW(ERR_USAGE, file << ", a file of the join, has no track " << pid << " (its tracks are " << list
                                      << "). Nothing was written.")
            }
            // What a file rules out (AC-4) is ruled out for the join: a line that names such a track ran through and
            // ended with "produced no frames at all" and a word on the codec of the line
            if (const auto why = found->second.m_srcParams.find("srcleftout"); why != found->second.m_srcParams.end())
                THROW(ERR_SOURCE, "Track " << pid << " of " << file << " cannot be read: " << why->second
                                           << ". Nothing was written.")
            // a Matroska track is told by the kind its codec name begins with (A_, V_, S_), as its type names an audio
            // codec only when one was recognised; other containers by the type they give
            const auto codecId = found->second.m_srcParams.find("srccodecid");
            const int trackKind = codecId != found->second.m_srcParams.end() && !codecId->second.empty()
                                      ? 1000 + static_cast<uint8_t>(codecId->second[0])
                                      : found->second.m_trackType;
            const auto [kind, isFirst] = firstKind.try_emplace(container, trackKind);
            if (!isFirst && kind->second != 0 && trackKind != 0 && trackKind != kind->second)
                THROW(ERR_USAGE, file << ", a file of the join, has a track " << pid
                                      << " of another kind than the first file of the join has. Nothing was written.")
        }
    }
    // A join of Matroska files with Opus sound: each file is asked for the padding at its end (the DiscardPadding of
    // its last block). The reader leaves the samples it and the next file's pre-skip make out at each joint, and the
    // padding at the end of the join is the last file's. A join was not asked about its tracks at all, so the end
    // of the last file played its padding.
    if (fileList.size() > 1 && pid > 0 && codec == "A_OPUS")
    {
        if (auto* opus = dynamic_cast<OpusStreamReader*>(codecReader))
        {
            std::vector<int64_t> paddings;
            for (const auto& name : fileList)
            {
                const std::string file = unquoteStr(trimStr(name));
                const std::string ext = strToUpperCase(extractFileExt(file));
                // .mks and .mk3d are Matroska as well, and an MP4 gives the padding by the end of its edit list: a
                // join of such files got no correction, and each later file came 20 ms later
                std::unique_ptr<AbstractDemuxer> probe;
                if (ext == "MKV" || ext == "MKA" || ext == "MKS" || ext == "MK3D" || ext == "WEBM" ||
                    isMemorySourceExt(ext))
                    probe = std::make_unique<MatroskaDemuxer>(m_readManager);
                else if (ext == "MP4" || ext == "M4A" || ext == "M4V" || ext == "MOV")
                    probe = std::make_unique<MovDemuxer>(m_readManager);
                else
                {
                    paddings.clear();
                    break;
                }
                probe->openFile(file);
                std::map<int32_t, TrackInfo> tracks;
                probe->getTrackList(tracks);
                int64_t ns = 0;
                if (const auto t = tracks.find(pid); t != tracks.end())
                    if (const auto d = t->second.m_srcParams.find("srcendpadding"); d != t->second.m_srcParams.end())
                        ns = strtoll(d->second.c_str(), nullptr, 10);
                paddings.push_back(ns);
            }
            if (!paddings.empty())
            {
                if (paddings.back() > 0 && addParams.find("srcendpadding") == addParams.end())
                    streamInfo.m_addParams["srcendpadding"] = std::to_string(paddings.back());
                opus->setJoinEndPadding(paddings);
            }
        }
    }
    // The padding at the end of an Opus track, the last file's in a join: a transport stream says it in its last
    // access unit, as a demux does in its last page
    if (codec == "A_OPUS")
        if (auto* opus = dynamic_cast<OpusStreamReader*>(codecReader))
            if (const auto pad = streamInfo.m_addParams.find("srcendpadding"); pad != streamInfo.m_addParams.end())
                opus->setEndTrim(strtoll(pad->second.c_str(), nullptr, 10));
    // ** THE SOUND OF AN MP4 STARTS WHERE ITS EDIT LIST SAYS. ** An encoder puts start-up samples in front of the sound
    // (1024 for AAC, 256 for AC-3, about 1100 for a LAME MP3), and the MP4 says in its edit list to start that much
    // into the track. That was ignored: the first frame, start-up samples and all, was placed with the first picture,
    // and the sound came that much late against the picture, 21 ms for AAC. The track's times are now moved back by it,
    // as a timeshift would move them, so the start-up samples come before the first picture, where the MP4 has them. A
    // Matroska output of AAC says it with CodecDelay instead (MatroskaMuxer), and so is left alone here. So does a
    // Matroska output of Opus (the pre-skip of its OpusHead) and of Vorbis (its first packet): moved back as well, the
    // sound came early by both, 7 ms for Opus.
    // A join of MP4 files ("a.mp4"+"b.mp4") is not asked about its tracks (see above), so its first file's edit list
    // start was not known and the sound of the join began with the encoder's priming. The first file is read on its
    // own for it; the priming of every later file is left out at its joint by the MP4 reader (MovDemuxer::openFile).
    if (fileList.size() > 1 && pid > 0 && !codec.empty() && codec[0] == 'A' &&
        streamInfo.m_addParams.find("srccodecdelay") == streamInfo.m_addParams.end())
    {
        const std::string ext = strToLowerCase(extractFileExt(unquoteStr(trimStr(fileList[0]))));
        if (ext == "mp4" || ext == "mov" || ext == "m4a" || ext == "m4v")
        {
            MovDemuxer probe(m_readManager);
            probe.openFile(unquoteStr(trimStr(fileList[0])));
            std::map<int32_t, TrackInfo> firstTracks;
            probe.getTrackList(firstTracks);
            if (const auto t = firstTracks.find(pid); t != firstTracks.end())
                for (const char* key :
                     {"srccodecdelay", "srcvideolead", "srcopusskip", "srcstartdelay", "srcstartknown"})
                    if (const auto d = t->second.m_srcParams.find(key); d != t->second.m_srcParams.end())
                        streamInfo.m_addParams[key] = d->second;
        }
        // The same for the start of a track of a join of Matroska files, which is that of its first file
        else if (ext == "mkv" || ext == "mka" || ext == "mks" || ext == "mk3d" || ext == "webm")
        {
            MatroskaDemuxer probe(m_readManager);
            probe.openFile(unquoteStr(trimStr(fileList[0])));
            std::map<int32_t, TrackInfo> firstTracks;
            probe.getTrackList(firstTracks);
            if (const auto t = firstTracks.find(pid); t != firstTracks.end())
                if (const auto d = t->second.m_srcParams.find("srcstartdelay"); d != t->second.m_srcParams.end())
                    streamInfo.m_addParams["srcstartdelay"] = d->second;
        }
    }
    // ** AN MP4 TRACK STARTS WHERE THE FILE SAYS, ALSO ON THE COMMAND LINE. ** A track that starts after the first
    // video track (its leading empty edits, a fragmented track's first tfdt, the composition time of its first sample
    // without an edit list, a start offset written as a long first sample) was given that start only in the listing,
    // as its Stream delay, which the window writes as timeshift=. A meta written by hand muxed every track from the
    // same moment: the sound of a file whose sound starts 0.5 s after its picture came 0.5 s early. The start is
    // applied where the meta gives no timeshift= (and the file name no delay), so a meta from the window, which
    // carries it as timeshift=, gets it once, as before. A Matroska source gives the start of its tracks the same way
    // (MatroskaDemuxer::loadTrackExtras).
    //
    // The same for the sound of a transport stream, a join of them and a playlist: the first PES of the track against
    // the first picture of the video of the (first) file that is shown (tsTrackStart). The sound of a file whose sound
    // starts 0.5 s after its picture came 0.5 s early, and a disc clip whose sound starts a few ms before its picture
    // had it that much late. Not for a playlist whose first play item starts after the first key picture of its clip:
    // the sound of such a part is cut to the time of its first picture (TSDemuxer::keptInPart). Only for the sound, as
    // the window writes it: a second video track of a transport stream is the other view, the enhancement layer or the
    // picture in picture, which go with the main video.
    // ** THE EDIT LIST START OF AN MP4 IS PART OF ITS LISTED DELAY. ** The listing gives the sound of an MP4 track with
    // an edit list start (srccodecdelay) the delay it is muxed with (MovDemuxer::getTrackDelay): its start, less what
    // the edit list skips, plus the pictures a cut file's video keeps. The window writes that delay as timeshift=, so a
    // timeshift= on such a line stands for the listed delay, as for a fragmented file: the track is put where the file
    // says, moved by the difference. A line with the listed delay muxes as one without timeshift=, and a demux names
    // the file with that delay, so the demuxed files muxed again keep it (it was lost).
    bool mp4EditStart = false;
    bool shiftOfListed = false;  // m_timeShift is what a timeshift= asks for beyond that delay
    int64_t mp4ListedMs = 0;
    if (pid > 0 && !codec.empty() && codec[0] == 'A' && !fileList.empty() &&
        streamInfo.m_addParams.find("srccodecdelay") != streamInfo.m_addParams.end())
    {
        const std::string ext = strToLowerCase(extractFileExt(unquoteStr(trimStr(fileList[0]))));
        mp4EditStart = ext == "mp4" || ext == "mov" || ext == "m4a" || ext == "m4v";
    }
    if (mp4EditStart)
    {
        const auto paramNs = [&](const char* key) -> int64_t
        {
            const auto it = streamInfo.m_addParams.find(key);
            return it == streamInfo.m_addParams.end() ? 0 : strtoll(it->second.c_str(), nullptr, 10);
        };
        const int64_t lead = paramNs("srcvideolead");
        const int64_t listedNs = paramNs("srcstartdelay") + (lead > 0 ? lead : 0) - paramNs("srccodecdelay");
        mp4ListedMs = (listedNs >= 0 ? listedNs + 500000 : listedNs - 500000) / 1000000;
        if (timeShiftGiven)
        {
            streamInfo.m_timeShift -= mp4ListedMs * (INTERNAL_PTS_FREQ / 1000);
            streamInfo.m_lastDTS = (std::max)(streamInfo.m_timeShift, int64_t{0});
            timeShiftGiven = false;
            shiftOfListed = true;
        }
    }
    // By how much timeshift= moves the track off the place its file gives it: the start of the track in its file is
    // part of it, as the window writes it. That of a transport stream is not measured here (movedFromStart).
    bool movedFromStart = false;
    int64_t movedBy = 0;
    if (timeShiftGiven || shiftOfListed)
        movedBy = std::llround(static_cast<double>(streamInfo.m_timeShift) * 1e9 / INTERNAL_PTS_FREQ);
    if (timeShiftGiven)
    {
        const auto start = streamInfo.m_addParams.find("srcstartdelay");
        movedFromStart = start == streamInfo.m_addParams.end();
        if (!movedFromStart)
            movedBy -= strtoll(start->second.c_str(), nullptr, 10);
    }
    if ((timeShiftGiven || shiftOfListed) && dataReader == &m_containerReader && !codec.empty() &&
        (codec[0] == 'A' || codec[0] == 'V'))
        m_containerReader.setMoved(streamInfo.m_readerID, codec[0] == 'V', movedBy, movedFromStart);
    int64_t tsStart = 0;  // 90 kHz ticks
    // the file the start is measured in
    std::string startFile = fileList.empty() ? std::string() : unquoteStr(trimStr(fileList[0]));
    bool tsStartKnown = false;
    bool tsStartOfFile = false;      // measured against the first track of a file without video
    bool tsStartOfProgram = false;   // or of a program whose video is not read, in a file with video
    bool tsStartOfItsVideo = false;  // against the video of its own program, not the first one of the file
    bool tsStartOfItsSound = false;  // against the earliest sound of a program without video, in a file with video

    // against the first picture of this later file of the join (tsSoundBeforePicture): the start against that picture,
    // and where the join lays it
    std::string startVideoFile;
    int64_t startAgainstPicture = 0;
    int64_t startPictureLaid = 0;
    if (!timeShiftGiven && pid > 0 && !codec.empty() && codec[0] == 'A' && !fileList.empty() &&
        streamInfo.m_addParams.find("srcstartdelay") == streamInfo.m_addParams.end() &&
        !(anyPart && !clipParts.empty() && clipParts[0].startCut))
    {
        // ** IN THE FIRST FILE OF A JOIN THAT HAS DATA. ** The start of the sound against its picture was measured in
        // the first file of the join: where that is an empty file, which the reader steps over, nothing was measured,
        // and the sound of a recording whose sound is sent ahead of its picture came late by that lead, 1.6 s.
        // ** AND IN THE FIRST ONE THAT HOLDS THE TRACK. ** A first file with data but without the track or a video (a
        // file of the subtitles alone) measured nothing as well, and the sound came 1.6 s late all the same. The start
        // is measured in the next file then. Nothing is measured in a pipe or a device that a later name of the join
        // is: it would be read here, and its data would be lost to the mux.
        std::string& first = startFile;
        size_t at = joinFileWithData(fileList);
        first = unquoteStr(trimStr(fileList[at]));
        const auto isTs = [](const std::string& name)
        {
            const std::string e = strToUpperCase(extractFileExt(name));
            return e == "TS" || e == "M2TS" || e == "MTS" || e == "M2T" || e == "SSIF";
        };
        const std::string ext = strToUpperCase(extractFileExt(first));
        if (at > 0 && TSDemuxer::isStreamFile(first))
        {
            // nothing measured
        }
        else if (isTs(first))
            for (;;)
            {
                bool holds = true;
                // what a file before said of itself goes with it
                tsStartOfFile = tsStartOfProgram = tsStartOfItsVideo = tsStartOfItsSound = false;
                tsStart =
                    tsTrackStart(m_readManager, first, SubTrackFilter::isSubTrack(pid) ? pid >> 16 : pid, &tsStartKnown,
                                 &tsStartOfFile, &tsStartOfProgram, &tsStartOfItsVideo, &tsStartOfItsSound, &holds);
                // a file of the sound alone: against the first picture of a later file, where its sound runs on
                if (holds && tsStartOfFile && !tsStartOfProgram && at + 1 < fileList.size())
                {
                    std::vector<std::string> names{first};
                    for (size_t later = joinFileWithData(fileList, at + 1); later < fileList.size() && later > at;
                         later = joinFileWithData(fileList, later + 1))
                    {
                        const std::string name = unquoteStr(trimStr(fileList[later]));
                        if (!isTs(name) || TSDemuxer::isStreamFile(name) || TSDemuxer::isEmptyJoinFile(name))
                            break;
                        names.push_back(name);
                        if (later + 1 >= fileList.size())
                            break;
                    }
                    int64_t across = 0;
                    if (names.size() > 1 &&
                        tsSoundBeforePicture(m_readManager, names, SubTrackFilter::isSubTrack(pid) ? pid >> 16 : pid,
                                             across, startAgainstPicture, startPictureLaid, startVideoFile))
                    {
                        tsStart = across;
                        tsStartKnown = true;
                        tsStartOfFile = false;
                    }
                }
                const size_t next = holds ? fileList.size() : joinFileWithData(fileList, at + 1);
                if (next >= fileList.size())
                    break;
                const std::string name = unquoteStr(trimStr(fileList[next]));
                if (!isTs(name) || TSDemuxer::isStreamFile(name))
                    break;
                at = next;
                first = name;
            }
        else if ((ext == "VOB" || ext == "MPG" || ext == "MPEG" || ext == "M2P" || ext == "EVO" || ext == "VRO" ||
                  ext == "PS" || ext == "MOD") &&
                 !SubTrackFilter::isSubTrack(pid))
            tsStart = psTrackStart(m_readManager, first, pid, &tsStartKnown);
    }
    if (!timeShiftGiven)
        if (const auto start = streamInfo.m_addParams.find("srcstartdelay");
            start != streamInfo.m_addParams.end() || tsStart != 0)
        {
            const int64_t ns = tsStart != 0 ? tsStart * 100000 / 9 : strtoll(start->second.c_str(), nullptr, 10);
            const auto ticks =
                tsStart != 0
                    ? tsStart * (INTERNAL_PTS_FREQ / 90000)
                    : static_cast<int64_t>(static_cast<double>(ns) * INTERNAL_PTS_FREQ / 1e9 + (ns > 0 ? 0.5 : -0.5));
            if (ticks != 0)
            {
                // for the name of a demuxed file, which carries the start as its delay (SingleFileMuxer)
                streamInfo.m_addParams["srcstartms"] = int64ToStr((ns + (ns > 0 ? 500000 : -500000)) / 1000000);
                streamInfo.m_timeShift += ticks;
                if (streamInfo.m_timeShift > 0)
                    streamInfo.m_lastDTS = largerOf(streamInfo.m_lastDTS, streamInfo.m_timeShift);
                const auto msText = [](const int64_t t)
                { return doubleToStr(static_cast<double>(t > 0 ? t : -t) / 90.0, 3) + " ms"; };
                if (!startVideoFile.empty())
                    LTRACE(LT_INFO, 2,
                           "Track " << pid << " of " << startFile << " starts " << msText(startAgainstPicture)
                                    << (startAgainstPicture > 0 ? " after" : " before") << " the first video track of "
                                    << startVideoFile
                                    << ", the first file of the join with a picture, on one clock with it. The join "
                                       "lays that picture "
                                    << msText(startPictureLaid) << " after the start of " << startFile
                                    << ", so the times of the track are moved " << (tsStart > 0 ? "on" : "back")
                                    << " by " << msText(tsStart) << ".");
                else
                    LTRACE(LT_INFO, 2,
                           "Track " << pid << " of " << startFile << " starts "
                                    << doubleToStr(static_cast<double>(ns > 0 ? ns : -ns) / 1e6, 3) << " ms "
                                    << (ns > 0 ? "after" : "before")
                                    << (tsStartOfProgram ? " the earliest sound of its program (its video is not read)"
                                        : tsStartOfFile  ? " the earliest sound of its program (the file has no video)"
                                        : tsStartOfItsSound ? " the earliest sound of its program (it has no video)"
                                        : tsStartOfItsVideo ? " the first video track of its program"
                                                            : " the first video track of the file")
                                    << ", so its times are moved by that much.");
            }
        }
    if (mp4EditStart)
        streamInfo.m_addParams["srcstartms"] = int64ToStr(mp4ListedMs);
    // ** A DEMUXED SOUND FILE SAYS ITS DELAY ALSO WHERE IT IS ZERO. ** The name of a demuxed file carries the start of
    // its track against the video ("DELAY -20ms"), and carried nothing where the track starts with the video. A name
    // without a delay then meant two things: no delay, or a file whose delay nobody looked at (#259). Where the
    // start was measured and is zero, the name says "DELAY 0ms" (also in a file without video, against the earliest
    // sound of its program). A track whose start is not known keeps its plain name; so does one that a mux moves by
    // the start-up samples of its codec (a
    // CodecDelay of a Matroska file) or by the pictures a cut MP4 keeps before its cut, whose place is not 0 to the
    // mux.
    if (m_demuxOutput && !timeShiftGiven && !codec.empty() && codec[0] == 'A' &&
        streamInfo.m_addParams.find("srcstartms") == streamInfo.m_addParams.end() &&
        streamInfo.m_addParams.find("srccodecdelay") == streamInfo.m_addParams.end() &&
        streamInfo.m_addParams.find("srcvideolead") == streamInfo.m_addParams.end() &&
        (tsStartKnown || streamInfo.m_addParams.find("srcstartknown") != streamInfo.m_addParams.end()))
        streamInfo.m_addParams["srcstartms"] = "0";
    // A cut file's video keeps the pictures before the cut (srcvideolead, see MovDemuxer::readMoov), so the sound
    // is moved back by its edit list start less that pre-roll. A Matroska output of AAC says the edit list start as
    // CodecDelay, and one of Opus says the pre-skip of its OpusHead (srcopusskip): only the rest is moved.
    if (!codec.empty() && codec[0] == 'A')
    {
        const auto paramNs = [&](const char* key) -> int64_t
        {
            const auto it = streamInfo.m_addParams.find(key);
            return it == streamInfo.m_addParams.end() ? 0 : strtoll(it->second.c_str(), nullptr, 10);
        };
        const int64_t editNs = paramNs("srccodecdelay");
        const int64_t leadNs = paramNs("srcvideolead");
        // the start-up samples of AAC from a Matroska file (its CodecDelay) rather than from an MP4 edit list
        const std::string firstExt =
            fileList.empty() ? std::string() : strToLowerCase(extractFileExt(unquoteStr(trimStr(fileList[0]))));
        const bool codecDelayFromMkv =
            firstExt == "mkv" || firstExt == "mka" || firstExt == "mk3d" || firstExt == "webm";
        int64_t backNs = editNs - leadNs;
        if (m_matroskaOutput && codec == "A_AAC")
            backNs = -leadNs;  // CodecDelay is the whole edit list start
        else if (m_matroskaOutput && codec == "A_OPUS")
        {
            const int64_t skipNs = paramNs("srcopusskip");
            backNs = (skipNs > 0 && editNs > skipNs ? editNs - skipNs : 0) - leadNs;  // CodecDelay is the pre-skip
        }
        else if (m_matroskaOutput && codec == "A_VORBIS")
            backNs = -leadNs;  // CodecDelay is the first packet
        if (backNs != 0)
        {
            streamInfo.m_timeShift -=
                static_cast<int64_t>(static_cast<double>(backNs) * INTERNAL_PTS_FREQ / 1e9 + (backNs > 0 ? 0.5 : -0.5));
            if (leadNs > 0)
                LTRACE(LT_INFO, 2,
                       "Track " << pid << " of " << unquoteStr(fileList[0]) << ": its edit list starts the sound "
                                << doubleToStr(static_cast<double>(editNs) / 1e6, 3)
                                << " ms into the track and the video keeps "
                                << doubleToStr(static_cast<double>(leadNs) / 1e6, 3)
                                << " ms before the cut, so its times are moved " << (backNs > 0 ? "back" : "on")
                                << " by " << doubleToStr(static_cast<double>(backNs > 0 ? backNs : -backNs) / 1e6, 3)
                                << " ms.");
            else
                LTRACE(LT_INFO, 2,
                       "Track " << pid << " of " << unquoteStr(fileList[0])
                                << (codecDelayFromMkv ? ": its CodecDelay starts the sound "
                                                      : ": its edit list starts the sound ")
                                << doubleToStr(static_cast<double>(editNs) / 1e6, 3)
                                << " ms into the track, so its times are moved back by that much.");
        }
    }
    // The tags at the end of a raw audio file are not read (FileReaderData::openStream), so they are not in the size
    // the reading is measured against either: the check that a mux read all of its sources would stop a file with a
    // big tag, and the progress line would never reach the end
    if (dynamic_cast<BufferedFileReader*>(dataReader) != nullptr &&
        SimplePacketizerReader::cutsEndTags(codecReader->getCodecInfo().codecID))
        for (const std::string& name : fileList)
            if (File tagFile; tagFile.open(name.c_str(), File::ofRead))
                fileSize -= SimplePacketizerReader::tagChainAtFileEnd(tagFile);
    m_totalSize += fileSize;
    if (m_secondReads.count(fileList[0]) > 0)
        m_secondReadSize += fileSize;

    if (auto* mergeReader = dynamic_cast<TrueHDAC3MergeReader*>(codecReader))
    {
        const auto itTrack = addParams.find("merge-ac3-track");
        const auto itFile = addParams.find("merge-ac3-file");
        const bool haveTrack = (itTrack != addParams.end() && !itTrack->second.empty());
        const bool haveFile = (itFile != addParams.end() && !itFile->second.empty());
        if (haveTrack && haveFile)
            THROW(ERR_INVALID_CODEC_FORMAT, "Specify only one of merge-ac3-track or merge-ac3-file.")

        if (haveTrack)
        {
            if (dataReader != &m_containerReader)
                THROW(ERR_INVALID_CODEC_FORMAT,
                      "merge-ac3-track is only supported when the TrueHD stream is inside a container (e.g. MKV).")
            const int r2 = m_containerReader.createReader(mergeReader->getTmpBufferSize());
            if (!m_containerReader.openStream(r2, fileList[0].c_str(), mergeReader->mergeAc3TrackPid(), &ac3CodecInfo))
                THROW(ERR_CANT_OPEN_STREAM, "Can't open merge-ac3-track stream: " << fileList[0])
            streamInfo.m_mergeAc3ReaderId = r2;
            streamInfo.m_mergeAc3DataReader = &m_containerReader;
            if (timeShiftGiven || shiftOfListed)
                m_containerReader.setMoved(r2, false, movedBy, movedFromStart);
            if (mergeAc3StartNs != 0)
            {
                mergeReader->setCoreStart(
                    static_cast<int64_t>(static_cast<double>(mergeAc3StartNs) * INTERNAL_PTS_FREQ / 1e9 +
                                         (mergeAc3StartNs > 0 ? 0.5 : -0.5)));
                LTRACE(
                    LT_INFO, 2,
                    "Track " << mergeReader->mergeAc3TrackPid() << " of " << unquoteStr(fileList[0]) << " starts "
                             << doubleToStr(
                                    static_cast<double>(mergeAc3StartNs > 0 ? mergeAc3StartNs : -mergeAc3StartNs) / 1e6,
                                    3)
                             << " ms " << (mergeAc3StartNs > 0 ? "after" : "before") << " track " << pid
                             << ", so its AC-3 core frames are moved by that much against the TrueHD.");
            }
        }
        else if (haveFile)
        {
            const std::string ac3File = unquoteStr(trimStr(itFile->second));
            AbstractReader* ac3Reader = m_readManager.getReader(ac3File.c_str());
            if (ac3Reader == nullptr)
                THROW(ERR_SOURCE, "merge-ac3-file: can't open reader for " << ac3File)
            const int r2 = ac3Reader->createReader(mergeReader->getTmpBufferSize());
            if (!ac3Reader->openStream(r2, ac3File.c_str(), 0, &ac3CodecInfo))
                THROW(ERR_CANT_OPEN_STREAM, "Can't open merge-ac3-file stream: " << ac3File)
            streamInfo.m_mergeAc3ReaderId = r2;
            streamInfo.m_mergeAc3DataReader = ac3Reader;
            // A source like the others: an output of its name was not refused, and was written over it
            streamInfo.m_sourceFiles.push_back(ac3File);
        }
    }

    return streamIndex;
}

// Every parameter a track line may legally carry. Collected from BOTH ways the code consumes
// them: the addParams.find() lookups, and the subtitle options that are matched by ITERATING the
// map (metaDemuxer.cpp, "addParam.first == ..."). Missing the second group would have made this
// warn about perfectly valid font settings.
static bool isKnownTrackParam(const std::string& name)
{
    static const std::set<std::string> known = {
        // general
        "track", "subTrack", "lang", "timeshift", "default", "secondary", "subClip", "track-name", "title", "dvd-title",
        "angle",
        // video
        "fps", "ar", "level", "video-width", "video-height", "insertSEI", "forceSEI", "autoSEI", "contSPS",
        "delPulldown", "stretch", "3d-plane", "hdr10-override", "save-srt",
        // audio
        "down-to-ac3", "down-to-dts", "merge-ac3-track", "merge-ac3-file", "drop-ac3-core", "split-ac3-core", "w64",
        "convert", "stereo",
        // picture in picture
        "pipCorner", "pipHOffset", "pipVOffset", "pipScale", "pipLumma",
        // text subtitles
        "font-name", "font-size", "font-color", "font-bold", "font-italic", "font-underline", "font-strike-out",
        "font-border", "font-charset", "line-spacing", "bottom-offset", "fadein-time", "fadeout-time", "keep-text",
        "fonts-dir", "ass-as-srt", "keep-textst", "forced-pictures", "no-forced-track",
        // set internally, never written by a user, but accepted so a round tripped meta does
        // not warn. srcdefault is the source container's own default track flag.
        "forced", "hearing-impaired", "visual-impaired", "text-descriptions", "original", "commentary", "enabled",
        "srclang", "srclangbcp47", "srcdefault", "srcname", "srcflags", "srccolour", "srcdisplay", "srcendpadding",
        "srcpgsrate", "srccrop", "srcfieldorder", "srcprojection", "srccodecdelay", "srcvideolead", "srcopusskip",
        "srcrighteye", "langbcp47", "srcvpxprivate", "srccodecid", "srcstartdelay", "srcstereomode", "srcalphamode",
        "srcstartms", "srcaacsbr", "srcstartknown",
        // a part of a playlist's PG track (an eye of a stereo subtitle, an aligned subtitle), a picture-in-picture one
        "srcpgpart", "srcpip"};
    return known.find(name) != known.end();
}

// The first source's title, and the attachments and file-wide tags of every source, each once.
std::string METADemuxer::getTitle()
{
    for (auto& [name, demuxerData] : m_containerReader.m_demuxers)
        if (demuxerData.m_demuxer && m_secondReads.count(name) == 0)
            if (std::string title = demuxerData.m_demuxer->getTitle(); !title.empty())
                return title;
    return {};
}

std::vector<std::vector<uint8_t>> METADemuxer::getPassThroughAttachments()
{
    std::vector<std::vector<uint8_t>> out;
    for (auto& [name, demuxerData] : m_containerReader.m_demuxers)
        if (demuxerData.m_demuxer)
            for (auto& raw : demuxerData.m_demuxer->getPassThroughAttachments())
                if (std::find(out.begin(), out.end(), raw) == out.end())
                    out.push_back(std::move(raw));
    return out;
}

std::vector<uint8_t> METADemuxer::getPlainMatroskaChapters()
{
    // In the order getChapters asks, so that this is the file the output's chapters come from
    for (const StreamInfo& stream : m_codecInfo)
        if (m_mplsStreamMap.find(splitQuotedStr(stream.m_fullStreamName.c_str(), '+').front()) != m_mplsStreamMap.end())
            return {};
    for (auto& [name, demuxerData] : m_containerReader.m_demuxers)
    {
        if (!demuxerData.m_demuxer || m_secondReads.count(name) > 0)
            continue;
        auto* mkv = dynamic_cast<MatroskaDemuxer*>(demuxerData.m_demuxer);
        // A Matroska file counts by its chapters as stored, also when its default edition shows none of them
        if (mkv ? mkv->getSourceEditions().chapters.empty() : demuxerData.m_demuxer->getChapters().empty())
            continue;
        const auto* join = dynamic_cast<const FileListIterator*>(demuxerData.m_iterator);
        if (!mkv || (join && (join->getFiles().size() > 1 ||
                              (!join->getRanges().empty() && join->getRanges().front().startNs >= 0))))
        {
            // A join, or a cut of one file, keeps the chapters the default editions show, and no other edition. Where
            // the default edition shows none, its chapters all hidden, the output had no chapters, without a word.
            if (mkv && join && mkv->getChapters().empty())
                LTRACE(LT_WARN, 2,
                       "Warning: the default edition of "
                           << join->getFiles().front() << " shows no chapter (they are all hidden). "
                           << (join->getFiles().size() > 1 ? "A join" : "A cut")
                           << " keeps only the chapters of the default editions, so the output has none of them. The "
                              "other editions are kept only from a single file that is not cut.");
            return {};
        }
        return mkv->getSourceEditions().chapters;
    }
    return {};
}

AbstractDemuxer::SourceEditions METADemuxer::getSourceEditions()
{
    for (auto& [name, demuxerData] : m_containerReader.m_demuxers)
        if (demuxerData.m_demuxer && m_secondReads.count(name) == 0)
            if (SourceEditions editions = demuxerData.m_demuxer->getSourceEditions();
                !editions.chapters.empty() || !editions.segmentUid.empty())
                return editions;
    return {};
}

std::map<int, std::vector<AbstractDemuxer::SourceTrackTag>> METADemuxer::getTrackTagsByStream()
{
    std::map<int, std::vector<SourceTrackTag>> out;
    std::map<std::string, std::map<uint64_t, std::vector<SourceTrackTag>>> byFile;
    for (const StreamInfo& si : m_codecInfo)
    {
        if (si.m_srcTrackUid == 0 || si.m_streamReader == nullptr)
            continue;
        const auto dit = m_containerReader.m_demuxers.find(si.m_streamName);
        if (dit == m_containerReader.m_demuxers.end() || dit->second.m_demuxer == nullptr)
            continue;
        auto [fit, added] = byFile.try_emplace(si.m_streamName);
        if (added)
            fit->second = dit->second.m_demuxer->getTrackTags();
        if (const auto t = fit->second.find(si.m_srcTrackUid); t != fit->second.end())
            out[si.m_streamReader->getStreamIndex()] = t->second;
    }
    return out;
}

std::map<int, std::pair<uint64_t, std::vector<std::vector<uint8_t>>>> METADemuxer::getBlockAdditionInfoByStream()
{
    std::map<int, std::pair<uint64_t, std::vector<std::vector<uint8_t>>>> out;
    for (const StreamInfo& si : m_codecInfo)
    {
        if (si.m_streamReader == nullptr || si.m_codec.empty() || (si.m_codec[0] != 'V' && si.m_codec[0] != 'A') ||
            SubTrackFilter::isSubTrack(si.m_pid))
            continue;
        const auto dit = m_containerReader.m_demuxers.find(si.m_streamName);
        if (dit == m_containerReader.m_demuxers.end() || dit->second.m_demuxer == nullptr)
            continue;
        uint64_t maxId = 0;
        std::vector<std::vector<uint8_t>> mappings;
        if (dit->second.m_demuxer->getBlockAdditionInfo(si.m_pid, maxId, mappings))
            out[si.m_streamReader->getStreamIndex()] = {maxId, std::move(mappings)};
    }
    return out;
}

// The packets of a stream reach the muxer with its timeshift added (readPacket), the demuxer kept them without
bool METADemuxer::takeBlockAdditions(const int streamIndex, const int64_t pts, std::vector<uint8_t>& out)
{
    for (const StreamInfo& si : m_codecInfo)
    {
        if (si.m_streamReader == nullptr || si.m_streamReader->getStreamIndex() != streamIndex)
            continue;
        const auto dit = m_containerReader.m_demuxers.find(si.m_streamName);
        return dit != m_containerReader.m_demuxers.end() && dit->second.m_demuxer &&
               dit->second.m_demuxer->takeBlockAdditions(si.m_pid, pts - si.m_timeShift, out);
    }
    return false;
}

std::vector<std::vector<uint8_t>> METADemuxer::getGlobalTags()
{
    std::vector<std::vector<uint8_t>> out;
    for (auto& [name, demuxerData] : m_containerReader.m_demuxers)
        if (demuxerData.m_demuxer)
            for (auto& raw : demuxerData.m_demuxer->getGlobalTags())
                if (std::find(out.begin(), out.end(), raw) == out.end())
                    out.push_back(std::move(raw));
    return out;
}

// The chapters of Matroska files joined one after the other, each file's moved to where the join puts it: where the
// video of the file before ends, less where the file's own video starts (see METADemuxer::getChapters). endNano, when
// given, gets where the last file's video ends on that clock, 0 when a length could not be read.
static std::vector<AVChapter> joinedMatroskaChapters(const BufferedReaderManager& readManager,
                                                     const std::vector<std::string>& parts, int64_t* endNano)
{
    std::vector<AVChapter> chapters;
    int64_t offsetNano = 0;
    int64_t prevEndNano = 0;
    if (endNano)
        *endNano = 0;
    for (size_t i = 0; i < parts.size(); ++i)
    {
        MatroskaDemuxer partDemuxer(readManager);
        partDemuxer.openFile(parts[i]);
        int64_t startNano = 0, partEndNano = 0;
        if (!partDemuxer.getVideoSpanNano(startNano, partEndNano))
        {
            startNano = 0;
            partEndNano = partDemuxer.getFileDurationNano();
        }
        if (i > 0)
            offsetNano += prevEndNano - startNano;
        for (AVChapter chapter : partDemuxer.getChapters())
        {
            chapter.start += offsetNano;
            if (chapter.end >= 0)
                chapter.end += offsetNano;
            if (chapter.start >= 0)
                chapters.push_back(std::move(chapter));
        }
        if (partEndNano <= 0)
        {
            if (i + 1 < parts.size())
                LTRACE(LT_WARN, 2,
                       "Warning: the length of "
                           << parts[i]
                           << " cannot be read (it has no Duration and no Cues), so the chapters of the "
                              "files joined after it are left out.");
            return chapters;
        }
        prevEndNano = partEndNano;
        if (endNano && i + 1 == parts.size())
            *endNano = offsetNano + partEndNano;
    }
    return chapters;
}

// The cache of playlists (m_mplsStreamMap) holds each playlist cut by itself under its name, as the line names it,
// the same as read under uncutKey, and the playlists of a line that joins playlists that go on from each other in one
// clip, cut together, under joinKey (cutJoin). No file name holds a line break.
static string uncutKey(const string& playlist) { return "\n" + playlist; }
static string joinKey(const string& line) { return line + "\n"; }

// The k-th playlist of a line as it is muxed: cut together with the others of a join, or by itself
static const MPLSParser* linePlaylist(const MPLSCache& cache, const string& line, const size_t k,
                                      const string& playlist)
{
    auto it = cache.find(joinKey(line) + std::to_string(k));
    if (it == cache.end())
        it = cache.find(playlist);
    return it == cache.end() ? nullptr : &it->second;
}

std::vector<AVChapter> METADemuxer::getChapters()
{
    // A Blu-ray playlist keeps its chapters as playlist marks rather than in any demuxer, so it
    // has to be walked separately. Mark times are relative to the play item they belong to, and
    // the play items run back to back, so each one's span has to be accumulated. Same arithmetic
    // the playlist listing uses in main.cpp; all values are 45 kHz ticks.
    //
    // Playlists joined with "+" ("a.mpls"+"b.mpls") are walked in the order the line joins them,
    // and the span keeps adding up from one playlist to the next, which is what the window adds
    // when it shows the chapters of joined playlists. The cache of parsed playlists used to be
    // walked instead. It is ordered by name and gave the marks of ONE playlist: the others lost
    // theirs, and when the join did not follow the names, the second playlist's marks landed at
    // the start (#27).
    for (const StreamInfo& stream : m_codecInfo)
    {
        std::vector<AVChapter> chapters;
        int64_t playItemOffset = 0;
        const std::vector<std::string> playlists = splitQuotedStr(stream.m_fullStreamName.c_str(), '+');
        for (size_t k = 0; k < playlists.size(); ++k)
        {
            // The same split getMplsInfo used to fill the cache, so a playlist is found under the
            // name it was stored with. A line that names anything else is not a playlist line.
            const MPLSParser* cached = linePlaylist(m_mplsStreamMap, stream.m_fullStreamName, k, playlists[k]);
            if (cached == nullptr)
                break;
            const MPLSParser& mpls = *cached;
            size_t markIndex = 0;
            for (size_t i = 0; i < mpls.m_playItems.size(); ++i)
            {
                for (; markIndex < mpls.m_marks.size(); ++markIndex)
                {
                    const PlayListMark& mark = mpls.m_marks[markIndex];
                    if (static_cast<size_t>(mark.m_playItemID) > i)
                        break;
                    const int64_t ticks =
                        static_cast<int64_t>(mark.m_markTime) - mpls.m_playItems[i].IN_time + playItemOffset;
                    if (ticks >= 0)
                        chapters.emplace_back(ticks * 1000000000LL / 45000LL, std::string());
                }
                playItemOffset += mpls.m_playItems[i].OUT_time - mpls.m_playItems[i].IN_time;
            }
        }
        if (!chapters.empty())
            return chapters;
    }
    // A DVD title keeps its chapters in the IFO files: where each starts in the title (dvdTitles.h)
    if (!m_dvdChapters.empty())
        return m_dvdChapters;

    for (auto& [name, demuxerData] : m_containerReader.m_demuxers)
    {
        if (!demuxerData.m_demuxer || m_secondReads.count(name) > 0)
            continue;
        std::vector<AVChapter> chapters = demuxerData.m_demuxer->getChapters();
        // A join ("a.mkv"+"b.mkv") is read through one demuxer that moves on from file to file, and only the file it
        // had open was asked, so every part after the first lost its chapters (#27). Each part is opened on its own
        // here, and its chapters are moved to where the join puts that part.
        //
        // That is where the VIDEO of the part before it ends: the video reader counts frames, and the next part's
        // first picture follows the last picture of the one before. The parts' Durations were added up instead, and a
        // Duration is where the longest track ends. On a DVD rip whose subtitle runs past the picture, that put the
        // second part's chapters 1.03 s late, and 0.096 s late where the audio ran past it (both measured frame by
        // frame on the output). A part's own clock may also start late, as the parts of a linked split do, so its
        // chapters are moved by the end of the video before it less the start of its own video. These are the
        // numbers the listing prints as "Video start" and "Video end", and the window places the chapters it shows
        // the same way. A part whose video cannot be measured (no Cues) counts by its Duration, as before; a part with
        // neither ends the list, because the chapters after it could not be placed, and that is said.
        const auto* join = dynamic_cast<const FileListIterator*>(demuxerData.m_iterator);
        if (join && !join->getRanges().empty() && join->getRanges().front().startNs >= 0)
        {
            // A play timeline: a chapter where each part starts, named as the chapter of the edition it comes from.
            chapters.clear();
            for (const JoinRange& range : join->getRanges())
            {
                if (!chapters.empty())
                    chapters.back().end = range.offsetNs;  // a part ends where the next one starts
                chapters.emplace_back(range.offsetNs, range.name);
            }
        }
        else if (join && join->getFiles().size() > 1 && dynamic_cast<MatroskaDemuxer*>(demuxerData.m_demuxer))
            chapters = joinedMatroskaChapters(m_readManager, join->getFiles(), nullptr);
        if (!chapters.empty())
            return chapters;
    }
    return {};
}

// The length a container file states, opened on its own: one file of a join.
static int64_t fileDurationNano(const BufferedReaderManager& readManager, const std::string& fileName)
{
    const std::string ext = strToLowerCase(extractFileExt(fileName));
    if (ext == "ts" || ext == "m2ts" || ext == "mts" || ext == "m2t" || ext == "ssif")
        return getTSDuration(fileName.c_str()) * 1000000000LL / 90000LL;
    if (ext == "vob" || ext == "mpg" || ext == "mpeg" || ext == "evo" || isVobSubPair(fileName))
        return getPSDuration(fileName.c_str()) * 1000000000LL / 90000LL;
    if (ext == "mkv" || ext == "mka" || ext == "mks" || ext == "mk3d" || ext == "webm")
    {
        MatroskaDemuxer part(readManager);
        part.openFile(fileName);
        return part.getFileDurationNano();
    }
    if (ext == "mp4" || ext == "m4v" || ext == "m4a" || ext == "mov")
    {
        MovDemuxer part(readManager);
        part.openFile(fileName);
        return part.getFileDurationNano();
    }
    return 0;  // a raw stream states no length
}

// The share of a transport stream file that the given tracks take, from the packets of 32 windows of 1 MB spread over
// the file; -1 when the file cannot be read or holds no packets there. pids as the meta gives them: a sub track is the
// stream of pid >> 16. payload: the part of the file's bytes that are packets, 188/204 for a file of 204-byte packets
// (below), else 1.
static double transportStreamShare(const std::string& fileName, const std::map<int32_t, DemuxerReadPolicy>& pids,
                                   double* payload)
{
    *payload = 1.0;
    // An estimate: the mux itself may never come to a place that cannot be read
    const failedReads::Aside look;
    File file;
    if (!file.open(fileName.c_str(), File::ofRead))
        return -1.0;
    int64_t fileSize = 0;
    file.size(&fileSize);
    std::set<int> wanted;
    for (const auto& [pid, policy] : pids) wanted.insert(SubTrackFilter::isSubTrack(pid) ? pid >> 16 : pid);
    constexpr int WINDOW_COUNT = 32;
    constexpr uint32_t WINDOW_BYTES = 1024 * 1024;
    std::vector<uint8_t> buf(WINDOW_BYTES);
    int64_t all = 0;
    int64_t kept = 0;
    int64_t of204 = 0;  // of all, the packets of 204 bytes
    for (int w = 0; w < WINDOW_COUNT; ++w)
    {
        const int64_t pos = fileSize > WINDOW_BYTES ? (fileSize - WINDOW_BYTES) / (WINDOW_COUNT - 1) * w : 0;
        if (file.seek(pos) != pos)
            break;
        const int n = file.read(buf.data(), WINDOW_BYTES);
        if (n <= 0)
            break;
        // the first sync byte that is followed by two more at the distance of a packet, of 188, 192 or 204 bytes
        for (int i = 0; i + 2 * 192 < n;)
        {
            int size = 0;
            for (const int ps : {188, 192})
                if (buf[i] == 0x47 && buf[i + ps] == 0x47 && buf[i + 2 * ps] == 0x47)
                    size = ps;
            // ** AND OF 204 BYTES. ** A file of 204-byte packets, which is read since 4.0.0, gave only the few sync
            // bytes that met by chance at 188 or 192: its share was about 1 % of what it is, so a disc was estimated at
            // 68 KB for 2.8 MB and a --disc-size far too small was taken before the mux. Its packets are counted now,
            // where neither of the other lengths fits. The 16 bytes after each go to no output (a packet is 188 bytes,
            // and the 16 are its Reed-Solomon check bytes, RS(204,188)): payload gives the part of the file that is
            // packets, so the same packets give the estimate they give in a .ts.
            if (size == 0 && i + 2 * 204 < n && buf[i] == 0x47 && buf[i + 204] == 0x47 && buf[i + 2 * 204] == 0x47)
                size = 204;
            if (size == 0)
            {
                ++i;
                continue;
            }
            for (; i + size <= n && buf[i] == 0x47; i += size)
            {
                ++all;
                of204 += size == 204 ? 1 : 0;
                if (wanted.count((buf[i + 1] & 0x1f) << 8 | buf[i + 2]))
                    ++kept;
            }
        }
        if (fileSize <= WINDOW_BYTES)
            break;
    }
    file.close();
    if (all > 0)
        *payload = 1.0 - 16.0 / 204.0 * static_cast<double>(of204) / static_cast<double>(all);
    return all > 0 ? static_cast<double>(kept) / static_cast<double>(all) : -1.0;
}

int64_t METADemuxer::selectedSourceSize()
{
    int64_t size = sourceSize();
    for (const auto& [name, demuxerData] : m_containerReader.m_demuxers)
    {
        // A file of its own, not a join or the clips of a playlist, which keep their whole size
        if (!demuxerData.m_demuxer || demuxerData.m_iterator || demuxerData.m_pids.empty())
            continue;
        if (m_secondReads.count(name) > 0)
            continue;  // the second read of a file: its size is not among the sources
        const std::string ext = strToUpperCase(extractFileExt(name));
        if (ext != "TS" && ext != "M2TS" && ext != "MTS" && ext != "M2T")
            continue;
        double payload = 1.0;
        const double share = transportStreamShare(name, demuxerData.m_pids, &payload);
        if (share < 0)
            continue;
        int64_t fileSize = 0;
        if (File file; file.open(name.c_str(), File::ofRead))
        {
            file.size(&fileSize);
            file.close();
        }
        // a tenth more and a point, as the windows are a sample of the file; of a file of 204-byte packets the packets
        // only (payload)
        const double keep = (std::min)(1.0, share * 1.1 + 0.01) * payload;
        size -= static_cast<int64_t>(static_cast<double>(fileSize) * (1.0 - keep));
    }
    return (std::max)(int64_t{0}, size);
}

int64_t METADemuxer::statedDurationNano(const bool sumJoins)
{
    int64_t longest = 0;
    std::set<std::string> joinsCounted;
    for (const StreamInfo& stream : m_codecInfo)
    {
        int64_t ticks = 0;  // 45 kHz, as in getChapters
        const std::vector<std::string> playlists = splitQuotedStr(stream.m_fullStreamName.c_str(), '+');
        for (size_t k = 0; k < playlists.size(); ++k)
        {
            const MPLSParser* cached = linePlaylist(m_mplsStreamMap, stream.m_fullStreamName, k, playlists[k]);
            if (cached == nullptr)
                break;
            for (const auto& item : cached->m_playItems) ticks += static_cast<int64_t>(item.OUT_time) - item.IN_time;
        }
        longest = (std::max)(longest, static_cast<int64_t>(ticks * 1000000000LL / 45000LL));
        // A join of files ("a.mkv"+"b.mkv") plays them one after the other, so its length is the sum of theirs. Its
        // demuxer, below, has only the first file open and states that file's length: a CBR disc of three joined
        // files was estimated at a third of its size and reported as fitting before the mux. Asked for only by that
        // estimate and the one of a cut, by the chapter count and by the checks of the clock's range where the times
        // are moved, as each file is opened again for it.
        if (!sumJoins || ticks != 0)
            continue;
        const std::vector<std::string> files = extractFileList(stream.m_fullStreamName);
        if (files.size() > 1 && joinsCounted.insert(stream.m_fullStreamName).second)
        {
            int64_t sum = 0;
            for (const std::string& file : files) sum += (std::max)(int64_t{0}, fileDurationNano(m_readManager, file));
            longest = (std::max)(longest, sum);
        }
    }
    for (auto& [name, demuxerData] : m_containerReader.m_demuxers)
        if (demuxerData.m_demuxer)
            longest = (std::max)(longest, demuxerData.m_demuxer->getFileDurationNano());
    return longest;
}

void METADemuxer::readClose()
{
    // the stream report of a scan: the block of each video track of the mux, in the order of the tracks
    if (StreamReport::wanted)
        for (const auto& codecInfo : m_codecInfo)
            if (auto* video = dynamic_cast<MPEGStreamReader*>(codecInfo.m_streamReader))
                video->giveStreamReport();
    for (const auto& codecInfo : m_codecInfo)
    {
        if (codecInfo.m_mergeAc3ReaderId >= 0)
        {
            if (codecInfo.m_mergeAc3DataReader)
                codecInfo.m_mergeAc3DataReader->deleteReader(codecInfo.m_mergeAc3ReaderId);
            else
                codecInfo.m_dataReader->deleteReader(codecInfo.m_mergeAc3ReaderId);
        }
        codecInfo.m_dataReader->deleteReader(codecInfo.m_readerID);
        delete codecInfo.m_streamReader;
    }
    m_codecInfo.clear();
}

// ---------------------------------------------------------------------------
// Discovery phase: self-contained probe of all tracks
// ---------------------------------------------------------------------------

// One half of a merged Dolby Vision track, cut out of probed Annex B data as HevcDolbyVisionFilter cuts it: the
// enhancement layer is each type 63 NAL without its two wrapper bytes, and the RPU; the base layer is the rest. The
// picture size of the half, probed on its own, goes to its discovery data.
// A track whose probed data holds no wrapped enhancement layer NAL has nothing to split off, and is refused here, by
// what the stream holds: the filter refuses such a track only after 32 pictures without one, so a shorter plain HEVC
// track was split into an empty second track and called successful.
static void probeSubTrack(uint8_t* data, const size_t size, const int subTrackNo, StreamDiscoveryData& dd,
                          const bool layerCanBeMade)
{
    static constexpr uint8_t startCode[4] = {0, 0, 0, 1};
    std::vector<uint8_t> half;
    int64_t wrapped = 0;
    int64_t rpu = 0;
    uint8_t* end = data + size;
    for (uint8_t* nal = NALUnit::findNextNAL(data, end); nal < end;)
    {
        uint8_t* next = NALUnit::findNALWithStartCode(nal, end, true);
        const uint8_t* nalEnd = next;
        if (next < end)
            while (nalEnd > nal && nalEnd[-1] == 0) --nalEnd;  // the zeroes of the next start code
        if (nalEnd - nal >= 2)
        {
            const auto type = static_cast<HevcUnit::NalType>(nal[0] >> 1 & 0x3f);
            const bool enhancement = type == HevcUnit::NalType::DVEL || type == HevcUnit::NalType::DVRPU;
            if (type == HevcUnit::NalType::DVEL)
                ++wrapped;
            else if (type == HevcUnit::NalType::DVRPU)
                ++rpu;
            if (enhancement == (subTrackNo == HevcDolbyVisionFilter::EL_SUB_TRACK))
            {
                half.insert(half.end(), startCode, startCode + 4);
                const uint8_t* from = type == HevcUnit::NalType::DVEL ? nal + 2 : nal;  // the wrapper
                half.insert(half.end(), from, nalEnd);
            }
        }
        nal = NALUnit::findNextNAL(next, end);
    }
    // A single layer track whose second layer is made (HevcDolbyVisionFilter::setLayerPicture): its base half is the
    // track without its RPUs, which `half` holds already, and its second half is the picture the layer is made of.
    const bool made = layerCanBeMade && wrapped == 0 && rpu > 0 && !dvLayer::picture().empty();
    if (made && subTrackNo == HevcDolbyVisionFilter::EL_SUB_TRACK)
        half = dvLayer::picture();
    if (wrapped == 0 && !made)
        THROW(ERR_SOURCE, (rpu > 0 ? "Dolby Vision: this track carries an RPU but no enhancement layer, so it is "
                                     "single layer and cannot be split into two."
                                   : "This HEVC track carries no Dolby Vision enhancement layer, so it cannot be "
                                     "split into two.")
                              << " Mux it as ONE track, without subTrack=.")
    // The enhancement layer half of a dual layer track is a layer whatever its RPUs say: a profile 8.1 file keeps the
    // disc's layer with converted, single layer RPUs (and the disc's own ones attached, put back as the layers are
    // separated), and that layer was taken for a picture of its own: a second track in Matroska, 0x1012 on a disc.
    if (subTrackNo == HevcDolbyVisionFilter::EL_SUB_TRACK)
        dd.dvRpuElPresent = 1;
    if (half.empty())
        return;
    HEVCStreamReader reader;
    if (!reader.checkStream(half.data(), static_cast<int>(half.size())).codecInfo.codecID)
        return;
    StreamDiscoveryData own;
    reader.fillVideoDiscoveryData(own);
    if (own.width > 0 && own.height > 0)
    {
        dd.width = own.width;
        dd.height = own.height;
    }
}

std::vector<StreamDiscoveryData> METADemuxer::discoverStreams() const
{
    const size_t trackCount = m_codecInfo.size();
    std::vector<StreamDiscoveryData> results(trackCount);

    // Group tracks by their source file so we only open each container once.
    // key = first file name, value = list of (index-into-m_codecInfo, pid)
    std::map<std::string, std::vector<std::pair<size_t, int>>> fileToTracks;
    for (size_t idx = 0; idx < trackCount; ++idx)
    {
        const StreamInfo& si = m_codecInfo[idx];
        fileToTracks[si.m_streamName].emplace_back(idx, si.m_pid);
    }

    for (const auto& [fileName, trackList] : fileToTracks)
    {
        const string unquoted = unquoteStr(fileName);
        const string fileExt = strToLowerCase(extractFileExt(unquoted));

        // --- Determine container type and create a temporary demuxer ---
        std::unique_ptr<AbstractDemuxer> demuxer;
        auto containerType = AbstractStreamReader::ContainerType::ctNone;

        if (fileExt == "m2ts" || fileExt == "mts" || fileExt == "ssif")
        {
            demuxer = std::make_unique<TSDemuxer>(m_readManager, "");
            containerType = AbstractStreamReader::ContainerType::ctM2TS;
        }
        else if (fileExt == "ts" || fileExt == "m2t")
        {
            demuxer = std::make_unique<TSDemuxer>(m_readManager, "");
            containerType = AbstractStreamReader::ContainerType::ctTS;
        }
        else if (fileExt == "vob" || fileExt == "mpg" || fileExt == "mpeg" || isVobSubPair(unquoted))
        {
            demuxer = std::make_unique<ProgramStreamDemuxer>(m_readManager);
            containerType = AbstractStreamReader::ContainerType::ctVOB;
        }
        else if (fileExt == "evo")
        {
            demuxer = std::make_unique<ProgramStreamDemuxer>(m_readManager);
            containerType = AbstractStreamReader::ContainerType::ctEVOB;
        }
        else if (fileExt == "mkv" || fileExt == "mka" || fileExt == "mks" || fileExt == "mk3d" || fileExt == "webm" ||
                 isMemorySourceExt(strToUpperCase(fileExt)))
        {
            demuxer = std::make_unique<MatroskaDemuxer>(m_readManager);
            containerType = AbstractStreamReader::ContainerType::ctMKV;
        }
        else if (fileExt == "mp4" || fileExt == "m4v" || fileExt == "m4a" || fileExt == "mov")
        {
            demuxer = std::make_unique<MovDemuxer>(m_readManager);
            containerType = AbstractStreamReader::ContainerType::ctMOV;
        }

        if (demuxer)
        {
            // its pauses of the sound are said by the mux (DetectStreamReader)
            if (const auto ts = dynamic_cast<TSDemuxer*>(demuxer.get()))
                ts->setQuietPauses();
            // Open and demux initial data
            try
            {
                demuxer->openFile(fileName);
            }
            catch (...)
            {
                // If the file can't be opened, skip discovery for tracks in this file
                continue;
            }

            const uint32_t fileBlockSize = demuxer->getFileBlockSize();
            if (fileBlockSize == 0)
                continue;  // avoid divide-by-zero in the detect loop for empty/edge containers
            DemuxedData demuxedData;
            std::map<int32_t, TrackInfo> acceptedPidMap;
            demuxer->getTrackList(acceptedPidMap);
            PIDSet acceptedPidSet;
            for (const auto& [pid, info] : acceptedPidMap) acceptedPidSet.insert(pid);
            int64_t discardedSize = 0;

            for (unsigned i = 0; i < DETECT_STREAM_BUFFER_SIZE / fileBlockSize; i++)
                demuxer->simpleDemuxBlock(demuxedData, acceptedPidSet, discardedSize);
            readLateTracks(demuxer.get(), demuxedData, acceptedPidMap, discardedSize);

            // For each track of interest in this file, probe
            for (const auto& [idx, pid] : trackList)
            {
                const StreamInfo& si = m_codecInfo[idx];
                StreamDiscoveryData& dd = results[idx];
                dd.codecName = si.m_codec;
                dd.trackID = pid;

                // A subTrack line names a SUB-PID, (pid << 16) + subTrack, while this probe opens
                // the container WITHOUT a subTrack filter and only ever produces the raw pid. Every
                // lookup of a sub-PID therefore missed and the probe below was skipped, so
                // discovery never ran for a subTrack stream and nothing it finds was applied:
                // the Dolby Vision flags, the frame rate, the codec private data. A merged Dolby
                // Vision track consequently lost its Dolby Vision when muxed to Matroska, because
                // the flags those records are built from are set here or not at all.
                //
                // The raw track is also the RIGHT thing to probe. It still carries the wrapped
                // enhancement layer and the RPU, which is what has to be seen; a split half does
                // not necessarily carry either.
                const int probePid = SubTrackFilter::isSubTrack(pid) ? (pid >> 16) : pid;

                // 1) Extract codec-private from the container
                int cpSize = 0;
                const uint8_t* cp = demuxer->getTrackCodecPrivate(probePid, cpSize);
                if (cp && cpSize > 0)
                    dd.codecPrivate.assign(cp, cp + cpSize);

                // 2) Get the demuxed elementary stream data for this PID
                auto demuxIt = demuxedData.find(probePid);
                if (demuxIt == demuxedData.end() || demuxIt->second.size() == 0)
                {
                    // No data demuxed for this track -- skip probe
                    continue;
                }
                StreamData& vect = demuxIt->second;

                // 3) Create a temporary reader and probe
                int containerDataType = 0;
                int containerStreamIndex = 0;
                if (acceptedPidMap.find(probePid) != acceptedPidMap.end())
                    containerDataType = acceptedPidMap[probePid].m_trackType;

                // Use detectTrackReader-style probing: try each reader type
                // Actually, we know the codec from the meta file, so create directly
                std::unique_ptr<AbstractStreamReader> tmpReader;
                try
                {
                    tmpReader.reset(createCodec(si.m_codec, si.m_addParams, si.m_streamName, true));
                }
                catch (...)
                {
                    continue;
                }
                if (!tmpReader)
                    continue;

                // Try as SimplePacketizerReader (audio codecs)
                auto* audioReader = dynamic_cast<SimplePacketizerReader*>(tmpReader.get());
                if (audioReader)
                {
                    dd = audioReader->probeStream(vect.data(), static_cast<int>(vect.size()), containerType,
                                                  containerDataType, containerStreamIndex);
                    dd.codecName = si.m_codec;
                    dd.trackID = pid;
                    // Restore codec-private (probeStream doesn't know about container data)
                    if (dd.codecPrivate.empty() && cp && cpSize > 0)
                        dd.codecPrivate.assign(cp, cp + cpSize);
                    continue;
                }

                // Try as MPEGStreamReader (video codecs)
                auto* videoReader = dynamic_cast<MPEGStreamReader*>(tmpReader.get());
                if (videoReader)
                {
                    // Pre-seed the container FPS so that checkStream() has it
                    // available.  Without this, streams that lack embedded
                    // timing info would leave fps=0 in the discovery data.
                    const double containerFps = correctFps(demuxer->getTrackFps(probePid));
                    if (containerFps > 0.0 && videoReader->getFPS() == 0.0)
                        videoReader->setFPS(containerFps);

                    CheckStreamRez rez;
                    // Each video reader has its own checkStream signature
                    if (auto* h264 = dynamic_cast<H264StreamReader*>(videoReader))
                        rez = h264->checkStream(vect.data(), static_cast<int>(vect.size()));
                    else if (auto* hevc = dynamic_cast<HEVCStreamReader*>(videoReader))
                        rez = hevc->checkStream(vect.data(), static_cast<int>(vect.size()));
                    else if (auto* vvc = dynamic_cast<VVCStreamReader*>(videoReader))
                        rez = vvc->checkStream(vect.data(), static_cast<int>(vect.size()));
                    else if (auto* av1 = dynamic_cast<AV1StreamReader*>(videoReader))
                    {
                        // a track its container declares as AV1, or names no codec for, may begin inside an OBU (#57),
                        // as the mux reads it (containerDeclaresAv1): its rate and description are found so too
                        if (const auto known = acceptedPidMap.find(probePid);
                            known != acceptedPidMap.end() && (known->second.m_av1Declared || known->second.m_bareTrack))
                            av1->setDeclaredAv1(true);
                        rez = av1->checkStream(vect.data(), static_cast<int>(vect.size()));
                    }
                    else if (auto* mpeg2 = dynamic_cast<MPEG2StreamReader*>(videoReader))
                        rez = mpeg2->checkStream(vect.data(), static_cast<int>(vect.size()));

                    if (rez.codecInfo.codecID)
                    {
                        dd.discovered = true;
                        dd.codecName = si.m_codec;
                        dd.trackID = pid;
                        dd.streamDescr = rez.streamDescr;
                        videoReader->fillVideoDiscoveryData(dd);

                        // The probe saw the MERGED track, so it reports Dolby Vision for
                        // whichever half asked. Only the enhancement layer carries the RPU,
                        // which is what the same picture probed as two separate elementary
                        // streams reports, and what the pairing depends on: a base layer that
                        // claims an RPU stops being treated as a base layer, and the muxer
                        // then writes disc PIDs 0x1015 and 0x1016 instead of 0x1011 and
                        // 0x1015. Measured, which is why this is here.
                        const int subTrackNo = SubTrackFilter::isSubTrack(pid) ? (pid & 0xFFFF) : 0;
                        if (subTrackNo != 0 && subTrackNo != HevcDolbyVisionFilter::EL_SUB_TRACK)
                        {
                            dd.isDVRPU = false;
                            dd.isDVEL = false;
                        }
                        // The size, though, is that of the half: probed whole, both halves had the size of the
                        // base, 3840 wide, and with the enhancement layer listed first the base could not be told
                        // by its size: the 1080p enhancement layer took 0x1011 and the base
                        // 0x1012, with no 0x1015. The half is cut out of the probed data as the subTrack filter
                        // cuts it, and probed on its own.
                        if (subTrackNo != 0 && dynamic_cast<HEVCStreamReader*>(videoReader))
                        {
                            const string kind = strToLowerCase(extractFileExt(unquoted));
                            // the containers a second layer can be made from, as addStream gives the filter its
                            // picture: Matroska, MP4 and a transport stream
                            probeSubTrack(vect.data(), vect.size(), subTrackNo, dd,
                                          kind == "mkv" || kind == "mk3d" || kind == "webm" || kind == "mka" ||
                                              kind == "mp4" || kind == "m4v" || kind == "mov" || kind == "ts" ||
                                              kind == "m2ts" || kind == "mts" || kind == "m2t");
                        }
                        // Restore codec-private from container
                        if (dd.codecPrivate.empty() && cp && cpSize > 0)
                            dd.codecPrivate.assign(cp, cp + cpSize);
                    }
                }
            }
            // demuxer goes out of scope and is destroyed
        }
        else
        {
            // Raw elementary stream (not in a container)
            for (const auto& [idx, pid] : trackList)
            {
                const StreamInfo& si = m_codecInfo[idx];
                StreamDiscoveryData& dd = results[idx];
                dd.codecName = si.m_codec;
                dd.trackID = pid;

                // Read raw bytes from the file
                File file;
                if (!file.open(unquoted.c_str(), File::ofRead))
                    continue;

                auto tmpBuffer = std::make_unique<uint8_t[]>(DETECT_STREAM_BUFFER_SIZE);
                const int len = file.read(tmpBuffer.get(), DETECT_STREAM_BUFFER_SIZE);
                file.close();
                if (len <= 0)
                    continue;

                // Create a temporary reader and probe
                std::unique_ptr<AbstractStreamReader> tmpReader;
                try
                {
                    tmpReader.reset(createCodec(si.m_codec, si.m_addParams, si.m_streamName, true));
                }
                catch (...)
                {
                    continue;
                }
                if (!tmpReader)
                    continue;

                auto* audioReader = dynamic_cast<SimplePacketizerReader*>(tmpReader.get());
                if (audioReader)
                {
                    dd = audioReader->probeStream(tmpBuffer.get(), len, containerType, 0, 0);
                    dd.codecName = si.m_codec;
                    dd.trackID = pid;
                    continue;
                }

                auto* videoReader = dynamic_cast<MPEGStreamReader*>(tmpReader.get());
                if (videoReader)
                {
                    CheckStreamRez rez;
                    if (auto* h264 = dynamic_cast<H264StreamReader*>(videoReader))
                        rez = h264->checkStream(tmpBuffer.get(), len);
                    else if (auto* hevc = dynamic_cast<HEVCStreamReader*>(videoReader))
                        rez = hevc->checkStream(tmpBuffer.get(), len);
                    else if (auto* vvc = dynamic_cast<VVCStreamReader*>(videoReader))
                        rez = vvc->checkStream(tmpBuffer.get(), len);
                    else if (auto* av1 = dynamic_cast<AV1StreamReader*>(videoReader))
                        rez = av1->checkStream(tmpBuffer.get(), len);
                    else if (auto* mpeg2 = dynamic_cast<MPEG2StreamReader*>(videoReader))
                        rez = mpeg2->checkStream(tmpBuffer.get(), len);

                    if (rez.codecInfo.codecID)
                    {
                        dd.discovered = true;
                        dd.codecName = si.m_codec;
                        dd.trackID = pid;
                        dd.streamDescr = rez.streamDescr;
                        videoReader->fillVideoDiscoveryData(dd);
                    }
                }
            }
        }
    }

    return results;
}

// ---------------------------------------------------------------------------

// A language may be written either way round: ISO 639-2 has a bibliographic code and a
// terminological one for twenty-four languages, German being "ger" and "deu".
//
// Three pairs were wrong in earlier versions: "may" gave Persian and "per" gave Malay, the two
// being swapped, and "mol" gave "rom", which is Romany rather than Romanian.
//
// The last column says whether the pair is still current. Four of these codes are DEPRECATED and
// are accepted on the way in only so that an older disc or an older meta file still reads: jaw for
// Javanese, mol for Moldavian, scc for Serbian and scr for Croatian. Twenty pairs remain, which is
// the number the registration authority publishes, and only those twenty may be PRODUCED. Without
// that distinction, asking for bibliographic codes would hand people codes that were withdrawn,
// and "ron" would come back as "mol" purely because it sits earlier in the table than "rum".
namespace
{
struct LangPair
{
    const char* bibliographic;
    const char* terminological;
    bool current;
};

const LangPair LANG_PAIRS[] = {
    {"alb", "sqi", true},  {"arm", "hye", true},  {"baq", "eus", true},  {"bur", "mya", true}, {"cze", "ces", true},
    {"chi", "zho", true},  {"dut", "nld", true},  {"ger", "deu", true},  {"gre", "ell", true}, {"fre", "fra", true},
    {"geo", "kat", true},  {"ice", "isl", true},  {"jaw", "jav", false}, {"mac", "mkd", true}, {"mao", "mri", true},
    {"may", "msa", true},  {"mol", "ron", false}, {"per", "fas", true},  {"rum", "ron", true}, {"scc", "srp", false},
    {"scr", "hrv", false}, {"slo", "slk", true},  {"tib", "bod", true},  {"wel", "cym", true},
};

LangCodeStyle g_langCodeStyle = LangCodeStyle::Terminological;

// Every two-letter code of ISO 639-1 with its ISO 639-2 codes, terminological and bibliographic, as the ISO 639-2
// registration authority lists them (183 rows). A BCP 47 tag uses the two-letter code where one exists.
struct Iso639_1
{
    const char* twoLetter;
    const char* terminological;
    const char* bibliographic;
};

const Iso639_1 ISO639_1[] = {
    {"aa", "aar", "aar"}, {"ab", "abk", "abk"}, {"ae", "ave", "ave"}, {"af", "afr", "afr"}, {"ak", "aka", "aka"},

    {"am", "amh", "amh"}, {"an", "arg", "arg"}, {"ar", "ara", "ara"}, {"as", "asm", "asm"}, {"av", "ava", "ava"},

    {"ay", "aym", "aym"}, {"az", "aze", "aze"}, {"ba", "bak", "bak"}, {"be", "bel", "bel"}, {"bg", "bul", "bul"},

    {"bi", "bis", "bis"}, {"bm", "bam", "bam"}, {"bn", "ben", "ben"}, {"bo", "bod", "tib"}, {"br", "bre", "bre"},

    {"bs", "bos", "bos"}, {"ca", "cat", "cat"}, {"ce", "che", "che"}, {"ch", "cha", "cha"}, {"co", "cos", "cos"},

    {"cr", "cre", "cre"}, {"cs", "ces", "cze"}, {"cu", "chu", "chu"}, {"cv", "chv", "chv"}, {"cy", "cym", "wel"},

    {"da", "dan", "dan"}, {"de", "deu", "ger"}, {"dv", "div", "div"}, {"dz", "dzo", "dzo"}, {"ee", "ewe", "ewe"},

    {"el", "ell", "gre"}, {"en", "eng", "eng"}, {"eo", "epo", "epo"}, {"es", "spa", "spa"}, {"et", "est", "est"},

    {"eu", "eus", "baq"}, {"fa", "fas", "per"}, {"ff", "ful", "ful"}, {"fi", "fin", "fin"}, {"fj", "fij", "fij"},

    {"fo", "fao", "fao"}, {"fr", "fra", "fre"}, {"fy", "fry", "fry"}, {"ga", "gle", "gle"}, {"gd", "gla", "gla"},

    {"gl", "glg", "glg"}, {"gn", "grn", "grn"}, {"gu", "guj", "guj"}, {"gv", "glv", "glv"}, {"ha", "hau", "hau"},

    {"he", "heb", "heb"}, {"hi", "hin", "hin"}, {"ho", "hmo", "hmo"}, {"hr", "hrv", "hrv"}, {"ht", "hat", "hat"},

    {"hu", "hun", "hun"}, {"hy", "hye", "arm"}, {"hz", "her", "her"}, {"ia", "ina", "ina"}, {"id", "ind", "ind"},

    {"ie", "ile", "ile"}, {"ig", "ibo", "ibo"}, {"ii", "iii", "iii"}, {"ik", "ipk", "ipk"}, {"io", "ido", "ido"},

    {"is", "isl", "ice"}, {"it", "ita", "ita"}, {"iu", "iku", "iku"}, {"ja", "jpn", "jpn"}, {"jv", "jav", "jav"},

    {"ka", "kat", "geo"}, {"kg", "kon", "kon"}, {"ki", "kik", "kik"}, {"kj", "kua", "kua"}, {"kk", "kaz", "kaz"},

    {"kl", "kal", "kal"}, {"km", "khm", "khm"}, {"kn", "kan", "kan"}, {"ko", "kor", "kor"}, {"kr", "kau", "kau"},

    {"ks", "kas", "kas"}, {"ku", "kur", "kur"}, {"kv", "kom", "kom"}, {"kw", "cor", "cor"}, {"ky", "kir", "kir"},

    {"la", "lat", "lat"}, {"lb", "ltz", "ltz"}, {"lg", "lug", "lug"}, {"li", "lim", "lim"}, {"ln", "lin", "lin"},

    {"lo", "lao", "lao"}, {"lt", "lit", "lit"}, {"lu", "lub", "lub"}, {"lv", "lav", "lav"}, {"mg", "mlg", "mlg"},

    {"mh", "mah", "mah"}, {"mi", "mri", "mao"}, {"mk", "mkd", "mac"}, {"ml", "mal", "mal"}, {"mn", "mon", "mon"},

    {"mr", "mar", "mar"}, {"ms", "msa", "may"}, {"mt", "mlt", "mlt"}, {"my", "mya", "bur"}, {"na", "nau", "nau"},

    {"nb", "nob", "nob"}, {"nd", "nde", "nde"}, {"ne", "nep", "nep"}, {"ng", "ndo", "ndo"}, {"nl", "nld", "dut"},

    {"nn", "nno", "nno"}, {"no", "nor", "nor"}, {"nr", "nbl", "nbl"}, {"nv", "nav", "nav"}, {"ny", "nya", "nya"},

    {"oc", "oci", "oci"}, {"oj", "oji", "oji"}, {"om", "orm", "orm"}, {"or", "ori", "ori"}, {"os", "oss", "oss"},

    {"pa", "pan", "pan"}, {"pi", "pli", "pli"}, {"pl", "pol", "pol"}, {"ps", "pus", "pus"}, {"pt", "por", "por"},

    {"qu", "que", "que"}, {"rm", "roh", "roh"}, {"rn", "run", "run"}, {"ro", "ron", "rum"}, {"ru", "rus", "rus"},

    {"rw", "kin", "kin"}, {"sa", "san", "san"}, {"sc", "srd", "srd"}, {"sd", "snd", "snd"}, {"se", "sme", "sme"},

    {"sg", "sag", "sag"}, {"si", "sin", "sin"}, {"sk", "slk", "slo"}, {"sl", "slv", "slv"}, {"sm", "smo", "smo"},

    {"sn", "sna", "sna"}, {"so", "som", "som"}, {"sq", "sqi", "alb"}, {"sr", "srp", "srp"}, {"ss", "ssw", "ssw"},

    {"st", "sot", "sot"}, {"su", "sun", "sun"}, {"sv", "swe", "swe"}, {"sw", "swa", "swa"}, {"ta", "tam", "tam"},

    {"te", "tel", "tel"}, {"tg", "tgk", "tgk"}, {"th", "tha", "tha"}, {"ti", "tir", "tir"}, {"tk", "tuk", "tuk"},

    {"tl", "tgl", "tgl"}, {"tn", "tsn", "tsn"}, {"to", "ton", "ton"}, {"tr", "tur", "tur"}, {"ts", "tso", "tso"},

    {"tt", "tat", "tat"}, {"tw", "twi", "twi"}, {"ty", "tah", "tah"}, {"ug", "uig", "uig"}, {"uk", "ukr", "ukr"},

    {"ur", "urd", "urd"}, {"uz", "uzb", "uzb"}, {"ve", "ven", "ven"}, {"vi", "vie", "vie"}, {"vo", "vol", "vol"},

    {"wa", "wln", "wln"}, {"wo", "wol", "wol"}, {"xh", "xho", "xho"}, {"yi", "yid", "yid"}, {"yo", "yor", "yor"},

    {"za", "zha", "zha"}, {"zh", "zho", "chi"}, {"zu", "zul", "zul"}};
}  // namespace

// why, as far as it can be told: the message named the file and nothing else, also for a file that is there and has a
// path too long for the system
// An image of a disc or a disc folder given as a source: an .iso was read as raw video ("Bad SEI detected", then a
// picture "larger than 256 MiB"), and a folder as an empty file on Linux, and nothing said what to give instead. The
// text says what the name is and what to give; empty for any other name.
std::string discSourceHint(const std::string& fileName)
{
    std::error_code ec;
    const std::filesystem::path path = pathOfName(fileName);
    std::string name = fileName;
    while (!name.empty() && (name.back() == '/' || name.back() == '\\')) name.pop_back();
    // A folder inside a disc image counts as one on the drive.
    const bool inImage = discImage::isInside(name);
    const auto folderAt = [&](const std::string& sub)
    {
        if (inImage)
            return discImage::isDir(sub.empty() ? name : name + "/" + sub);
        return std::filesystem::is_directory(sub.empty() ? path : path / sub, ec);
    };
    if (folderAt(""))
    {
        const std::string last = strToUpperCase(name.substr(name.find_last_of("/\\") + 1));
        if (last == "BDMV" || folderAt("BDMV"))
            return "it is a Blu-ray folder. Give the playlist of the title as the source, BDMV/PLAYLIST/<number>.mpls, "
                   "or add title=main or title=<number> to the line (tsMuxeR <folder> lists the titles), or use "
                   "--bdmv-to-iso to write the folder into an ISO image";
        if (last == "VIDEO_TS" || folderAt("VIDEO_TS"))
            return "it is a DVD folder. Give the .vob files of the title in VIDEO_TS as the source";
        if (const size_t discs = discsInFolder(name).size(); discs > 0)
            return "it is a folder that holds " + std::to_string(discs) + (discs == 1 ? " disc" : " discs") +
                   " (tsMuxeR <folder> names them). Give one of them with title=main or title=<number>, or a file, "
                   "as the source";
        return "it is a folder. Give a file as the source";
    }
    if (!inImage && strToLowerCase(extractFileExt(name)) == "iso" &&
        std::filesystem::is_regular_file(pathOfName(name), ec))
    {
        // An image is read where the path goes on inside it.
        if (discImage::isDir(name + "/BDMV"))
            return "it is a disc image. Give the playlist of the title inside it as the source, " + name +
                   "/BDMV/PLAYLIST/<number>.mpls, or add title=main or title=<number> to the line (tsMuxeR <image> "
                   "lists the titles)";
        if (discImage::isDir(name + "/VIDEO_TS"))
            return "it is a disc image. Give the .vob files of the title inside it as the source, " + name +
                   "/VIDEO_TS/VTS_<number>_<part>.VOB";
        if (const std::string reason = discImage::unreadableReason(name); !reason.empty())
            return "it is a disc image that cannot be read: " + reason;
        return "it is a disc image with no Blu-ray or DVD folder";
    }
    return {};
}

std::string openFailureReason(const std::string& fileName)
{
    std::error_code ec;
    const std::filesystem::path path = pathOfName(fileName);
    if (discImage::isInside(fileName))
        return discImage::isDir(fileName) ? " (" + discSourceHint(fileName) + ")"
                                          : " (the disc image has no such file)";
    if (!std::filesystem::exists(path, ec) && !ec)
        return " (it does not exist)";
    if (std::filesystem::is_directory(path, ec))
        return " (" + discSourceHint(fileName) + ")";
#ifdef _WIN32
    if (fileName.size() >= 260)
        return " (its path has " + std::to_string(fileName.size()) +
               " characters, more than this system opens by default)";
#endif
    return " (the system refused to open it; check that it can be read and is not in use)";
}

std::string iso639FromBcp47(const std::string& tag)
{
    std::string primary = tag.substr(0, tag.find('-'));
    for (char& c : primary) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    if (primary.size() == 2)
    {
        for (const auto& row : ISO639_1)
            if (primary == row.twoLetter)
                return row.terminological;
        return {};
    }
    if (primary.size() == 3)
        return toIso639_2T(primary);
    return {};  // "x-...", "i-..." and other forms without a language subtag
}

void setLangCodeStyle(const LangCodeStyle style) { g_langCodeStyle = style; }

LangCodeStyle getLangCodeStyle() { return g_langCodeStyle; }

std::string toIso639_2T(const std::string& lang)
{
    for (const auto& [bibliographic, terminological, current] : LANG_PAIRS)
        if (lang == bibliographic)
            return terminological;
    return lang;
}

std::string toIso639_2B(const std::string& lang)
{
    for (const auto& [bibliographic, terminological, current] : LANG_PAIRS)
        if (current && lang == terminological)
            return bibliographic;
    return lang;
}

// What a language read out of a source is reported as. Nothing here touches what gets WRITTEN: a
// lang= in a meta file reaches the disc exactly as typed whatever this is set to.
std::string applyLangCodeStyle(const std::string& lang)
{
    switch (g_langCodeStyle)
    {
    case LangCodeStyle::Source:
        return lang;
    case LangCodeStyle::Bibliographic:
        return toIso639_2B(toIso639_2T(lang));
    case LangCodeStyle::Terminological:
    default:
        return toIso639_2T(lang);
    }
}

bool isLanguageCode(const std::string& lang)
{
    return lang.size() == 3 && std::all_of(lang.begin(), lang.end(), [](const char c)
                                           { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); });
}

// The kind a track's container declares (DeclaredKind). A transport stream by its stream type, ITU-T H.222.0 Table
// 2-34 and the Blu-ray stream_coding_type: 0x80 (LPCM on a disc, DigiCipher II video in ATSC) names no kind, and
// neither does 0x06 (private data) on its own. A DVB stream carries AC-3, E-AC-3 and DTS as stream type 0x06 with
// the descriptor of EN 300 468 that names the codec (TS 101 154), so 0x06 with such a descriptor is sound, as the
// stream types 0x81, 0x87 and 0x82 are (TrackInfo::m_soundDescriptor). A Matroska file by the first letter of the
// codec ID, A_ for sound and V_ for video, as its specification names them. Other containers declare nothing here.
// The descriptor of a stream type 0x06 track that names its sound codec, or 0. A subtitling or teletext descriptor
// beside it says what the track is: a DVB subtitle track whose PMT entry also held an AC-3 descriptor was probed as
// AC-3 only and listed "Can't detect stream type".
static int soundDescriptorOf(const TrackInfo& track)
{
    if (track.m_dvbDescriptor == static_cast<int>(TSDescriptorTag::DVB_SUBTITLING) ||
        track.m_dvbDescriptor == static_cast<int>(TSDescriptorTag::DVB_TELETEXT))
        return 0;
    return track.m_soundDescriptor;
}

static DeclaredKind declaredKindOf(const AbstractStreamReader::ContainerType containerType, const TrackInfo& track)
{
    using CT = AbstractStreamReader::ContainerType;
    if (containerType == CT::ctTS || containerType == CT::ctM2TS)
    {
        switch (track.m_trackType)
        {
        case 0x03:  // MPEG-1 audio
        case 0x04:  // MPEG-2 audio
        case 0x0F:  // AAC, ADTS
        case 0x11:  // AAC, LATM
        case 0x81:  // AC-3
        case 0x82:  // DTS
        case 0x83:  // TrueHD
        case 0x84:  // E-AC-3
        case 0x85:  // DTS-HD
        case 0x86:  // DTS-HD Master Audio
        case 0x87:  // E-AC-3 (ATSC), DRA (Blu-ray)
        case 0x88:
        case 0xA1:  // E-AC-3, secondary audio of a disc
        case 0xA2:  // DTS-HD, secondary audio of a disc
            return DeclaredKind::Sound;
        case 0x01:  // MPEG-1 video
        case 0x02:  // MPEG-2 video
        case 0x10:  // MPEG-4 Part 2
        case 0x1B:  // H.264
        case 0x20:  // MVC
        case 0x24:  // HEVC
        case 0x25:  // HEVC temporal subset
        case 0x33:  // VVC
        case 0xEA:  // VC-1
            return DeclaredKind::Video;
        case 0x06:  // private data, sound where a descriptor names its codec
            return soundDescriptorOf(track) ? DeclaredKind::Sound : DeclaredKind::None;
        default:
            return DeclaredKind::None;
        }
    }
    if (containerType == CT::ctMKV)
    {
        const auto id = track.m_srcParams.find("srccodecid");
        if (id != track.m_srcParams.end() && strStartWith(id->second, "A_"))
            return DeclaredKind::Sound;
        if (id != track.m_srcParams.end() && strStartWith(id->second, "V_"))
            return DeclaredKind::Video;
    }
    return DeclaredKind::None;
}

// A track found as the other kind than its container declares: detectTrackReader found nothing of the declared kind
// and took what the other kind's probes found, as it always did. That was said nowhere, so a sound track listed as
// AV1 looked like any other video track. Said once for each track and file.
static void warnKindMismatch(const std::string& fileName, const int trackId, const TrackInfo& track,
                             const DeclaredKind declared, const CheckStreamRez& found)
{
    const std::string& program = found.codecInfo.programName;
    const bool sound = strStartWith(program, "A_");
    const bool video = strStartWith(program, "V_");
    if (!(declared == DeclaredKind::Sound && video) && !(declared == DeclaredKind::Video && sound))
        return;
    // Said once per file and track; a quiet look at the file says nothing and does not use the once up
    static std::set<std::pair<std::string, int>> said;
    if (traceWarnings::silent || !said.insert({fileName, trackId}).second)
        return;
    std::ostringstream how;
    if (const auto id = track.m_srcParams.find("srccodecid"); id != track.m_srcParams.end() && !id->second.empty())
        how << "codec ID " << id->second;
    else
        how << "stream type 0x" << std::hex << track.m_trackType << std::dec;
    switch (static_cast<StreamType>(track.m_soundDescriptor))
    {
    case StreamType::AUDIO_AC3:
        how << " with the AC-3 descriptor";
        break;
    case StreamType::AUDIO_EAC3_ATSC:
        how << " with the E-AC-3 descriptor";
        break;
    case StreamType::AUDIO_DTS:
        how << " with the DTS descriptor";
        break;
    case StreamType::AUDIO_AAC:
        how << " with the AAC descriptor";
        break;
    default:
        break;
    }
    const char* declaredAs = declared == DeclaredKind::Sound ? "sound" : "video";
    const char* holds = video ? "video" : "sound";
    LTRACE(LT_WARN, 2,
           "Warning: track " << trackId << " of " << fileName << " is declared as " << declaredAs << " (" << how.str()
                             << "), but holds " << holds << " (" << found.codecInfo.displayName << "); it is muxed as "
                             << holds << ".");
}

DetectStreamRez METADemuxer::DetectStreamReader(const BufferedReaderManager& readManager, const string& sourceName,
                                                bool calcDuration, const std::vector<std::string>& laterFiles)
{
    // the file by the name it is read as: a container under another name by the name of what it is (readAsName)
    const string fileName = [&]
    {
        const string plain = unquoteStr(sourceName);
        const string as = readAsName(plain, strToLowerCase(extractFileExt(plain)));
        return as == plain ? sourceName : as;
    }();
    AVChapters chapters;
    int64_t fileDuration = 0;
    int64_t videoStart = 0, videoEnd = 0;
    std::string writingApp;
    std::string noTracksReason;
    vector<CheckStreamRez> streams, Vstreams;
    Vstreams.reserve(23);
    std::unique_ptr<AbstractDemuxer> demuxer;
    auto unquoted = unquoteStr(fileName);
    string fileExt = strToLowerCase(extractFileExt(unquoted));
    prepareMemorySource(unquoted);  // listed as the Matroska file of its tracks
    AbstractStreamReader::ContainerType containerType = AbstractStreamReader::ContainerType::ctNone;
    CLPIParser clpi;
    bool clpiParsed = false;
    if (fileExt == "m2ts" || fileExt == "mts" || fileExt == "ssif")
    {
        demuxer = std::make_unique<TSDemuxer>(readManager, "");
        containerType = AbstractStreamReader::ContainerType::ctM2TS;
        string clpiFileName = findBluRayFile(extractFileDir(unquoted), "CLIPINF", extractFileName(unquoted) + ".clpi");
        if (!clpiFileName.empty())
            clpiParsed = clpi.parse(clpiFileName.c_str());
    }
    else if (fileExt == "ts" || fileExt == "m2t")
    {
        demuxer = std::make_unique<TSDemuxer>(readManager, "");
        containerType = AbstractStreamReader::ContainerType::ctTS;
    }
    else if (fileExt == "vob" || fileExt == "mpg" || fileExt == "mpeg" || isVobSubPair(unquoted))
    {
        demuxer = std::make_unique<ProgramStreamDemuxer>(readManager);
        containerType = AbstractStreamReader::ContainerType::ctVOB;
    }
    else if (fileExt == "evo")
    {
        demuxer = std::make_unique<ProgramStreamDemuxer>(readManager);
        containerType = AbstractStreamReader::ContainerType::ctEVOB;
    }
    else if (fileExt == "mkv" || fileExt == "mka" || fileExt == "mks" || fileExt == "mk3d" || fileExt == "webm" ||
             isMemorySourceExt(strToUpperCase(fileExt)))
    {
        demuxer = std::make_unique<MatroskaDemuxer>(readManager);
        containerType = AbstractStreamReader::ContainerType::ctMKV;
    }
    else if (fileExt == "mp4" || fileExt == "m4v" || fileExt == "m4a" || fileExt == "mov")
    {
        demuxer = std::make_unique<MovDemuxer>(readManager);
        containerType = AbstractStreamReader::ContainerType::ctMOV;
    }

    if (demuxer)
    {
        uint32_t fileBlockSize = demuxer->getFileBlockSize();

        if (const auto ts = dynamic_cast<TSDemuxer*>(demuxer.get()))
            ts->setLaterFiles(laterFiles);
        // ** A PAUSE OF THE SOUND IS SAID ONCE, OF A TRACK THE MUX TAKES. ** The look a mux job takes at a TS reads
        // every track of the file, and said the pauses of the sound of tracks the job does not take, and the first
        // pause of a track it takes once more before the mux said it. Only the mux says them now; a listing of the
        // file says them as before.
        if (const auto ts = dynamic_cast<TSDemuxer*>(demuxer.get()); ts && jobOpen())
            ts->setQuietPauses();
        demuxer->openFile(fileName);
        int64_t discardedSize = 0;
        DemuxedData demuxedData;
        map<int32_t, TrackInfo> acceptedPidMap;
        demuxer->getTrackList(acceptedPidMap);
        // ** A TS WITHOUT THE TABLES THAT NAME ITS TRACKS IS SAID SO. ** A recording cut out of a stream, or one that
        // kept only some of its PIDs, can have no PAT, or no PMT: the listing finds its tracks by them, so it showed
        // only a duration, with no track and no word why. The reason is kept for the listing alone, which raises it:
        // a meta line that names the codec and the PID muxes such a track all the same (track=), and the probes of
        // that mux (delPulldown, the 3D planes) go on as before when this file lists nothing.
        if (const auto* ts = dynamic_cast<TSDemuxer*>(demuxer.get()); ts && acceptedPidMap.empty())
        {
            const std::string missing = ts->missingProgramTable() ? ts->missingProgramTable() : "";
            const std::string scope = ts->tableScanWholeFile() ? "" : " in its first 64 MB";
            std::ostringstream why;
            if (missing == "PAT")
                why << "The file " << unquoted << " is a transport stream without a PAT (program association table)"
                    << scope
                    << ". tsMuxeR lists the tracks of a TS from its PAT and the PMT it names, so it can list no track "
                       "of this file. A recording cut out of a stream, or one that kept only some of its PIDs, can "
                       "lack the PAT.";
            else if (missing == "PMT")
                why << "The file " << unquoted << " names its programs in a PAT, but has no PMT (program map table) of "
                    << "them" << scope
                    << ". tsMuxeR lists the tracks of a TS from its PMT, so it can list no track of this file. A "
                       "recording that kept only some of its PIDs can lack the PMT.";
            noTracksReason = why.str();
        }
        if (const auto* ts = dynamic_cast<TSDemuxer*>(demuxer.get()); ts && ts->tracksFromPesHeaders())
            LTRACE(LT_INFO, 2,
                   "The file " << unquoted
                               << " is a transport stream without a PAT (program association table): its tracks are "
                                  "found by the PES headers of their packets, and their codecs from their data, so "
                                  "there are no languages.");
        PIDSet acceptedPidSet;
        for (const auto& itr : acceptedPidMap) acceptedPidSet.insert(itr.first);
        for (auto& itr : demuxedData)
        {
            StreamData& vect = itr.second;
            vect.reserve(fileBlockSize);
        }

        bool wholeTracks = false;  // the file was read to its end: the data of each track is all of it
        const std::map<uint64_t, int64_t> trackBytes = demuxer->getTrackBytes();
        for (unsigned i = 0; i < DETECT_STREAM_BUFFER_SIZE / fileBlockSize; i++)
            if (demuxer->simpleDemuxBlock(demuxedData, acceptedPidSet, discardedSize) == BufferedReader::DATA_EOF)
                wholeTracks = true;
        readLateTracks(demuxer.get(), demuxedData, acceptedPidMap, discardedSize);
        // The Stream delay of the sound is taken against the picture the video reader shows first, as the mux takes it
        // (tsTrackStart): an HEVC stream that begins with a random access picture is timed from that picture
        // ** EACH PROGRAM BY ITS OWN VIDEO. ** Of a multiplex the rule was taken from the first video of the file, and
        // the sound of an HEVC program beside an H.264 one was listed against its first picture shown, not its first
        // PES, as the mux places it. Each video track is asked now, and a track's delay takes the rule of the video
        // of its own program (TSDemuxer::getTrackDelay).
        if (auto* ts = dynamic_cast<TSDemuxer*>(demuxer.get()))
            for (const auto& [videoPid, video] : acceptedPidMap)
                if (const auto data = demuxedData.find(videoPid);
                    video.m_trackType == static_cast<int>(StreamType::VIDEO_H265) && data != demuxedData.end() &&
                    hevcStartsAtRandomAccess(data->second) == 1)
                    ts->setVideoTimedFromFirstPes(videoPid);

        for (auto& itr : demuxedData)
        {
            StreamData& vect = itr.second;
            const DeclaredKind declared = declaredKindOf(containerType, acceptedPidMap[itr.first]);
            // A stream type 0x06 track whose descriptor names its sound is read as the stream type of that codec:
            // a damaged AC-3, E-AC-3 or DTS track of a DVB stream is then found as it is under 0x81, 0x87 or 0x82
            // (the readers' declaredByContainer)
            const int soundDescriptor = soundDescriptorOf(acceptedPidMap[itr.first]);
            // A track the container declares as AV1 may begin inside an OBU (#57): the AV1 reader is asked first, and
            // told so. Where it finds no AV1, every probe is asked as for any track.
            // ** A TRACK THE PROGRAM MAP SAYS NOTHING OF IS LOOKED AT FOR AV1 TOO. ** Stream type 0x06 is "private
            // data", the type of anything without a number of its own, and without a descriptor it names no codec.
            // Some muxers write AV1 so, in the low overhead format: the listing said "Can't detect stream type", and
            // the window could not offer the track. The AV1 reader is asked for it on the strict rule of such data
            // alone (a chain of 16 sized OBUs, a sequence header and a frame; no start code is searched for, as stray
            // ones occur in sound), and every probe after it where it finds none.
            CheckStreamRez trackRez;
            if (acceptedPidMap[itr.first].m_av1Declared || acceptedPidMap[itr.first].m_bareTrack)
            {
                AV1StreamReader av1;
                av1.setDeclaredAv1(true);
                av1.setBareTrack(!acceptedPidMap[itr.first].m_av1Declared);
                trackRez = av1.checkStream(vect.data(), static_cast<int>(vect.size()));
            }
            // ** CODED SOUND IN THE PCM OF A CONTAINER IS LISTED AS WHAT IT IS. ** AC-3, E-AC-3 or DTS packed for a
            // digital output, as a capture of S/PDIF or HDMI holds it, in the PCM of a Matroska or MP4 file (handed on
            // in the form of a WAV) or in the LPCM track of an M2TS, was listed as LPCM and muxed as such, which plays
            // as noise, with a warning. It is listed as the coded sound it holds, from its frames, as from a WAV file,
            // and the reader of a mux takes the frames out of the bursts (BurstUnpacker).
            if (!trackRez.codecInfo.codecID && vect.size() >= 64)
            {
                const int size = static_cast<int>(vect.size());
                const bool wavTrack = (containerType == AbstractStreamReader::ContainerType::ctMKV ||
                                       containerType == AbstractStreamReader::ContainerType::ctMOV) &&
                                      memcmp(vect.data(), "RIFF", 4) == 0;
                const bool lpcmTrack =
                    dynamic_cast<TSDemuxer*>(demuxer.get()) &&
                    acceptedPidMap[itr.first].m_trackType == static_cast<int>(StreamType::AUDIO_LPCM);
                std::vector<uint8_t> samples, frames;
                for (const auto codec : {BurstUnpacker::Codec::ac3, BurstUnpacker::Codec::dts})
                {
                    int wavData = 0;
                    if (wavTrack && BurstUnpacker::wavForm(vect.data(), size, wavData, nullptr, codec) ==
                                        BurstUnpacker::WavForm::bursts)
                        samples.assign(vect.data() + wavData, vect.data() + vect.size());
                    else if (lpcmTrack && BurstUnpacker::lpcmBurstsAt(vect.data(), size, codec))
                    {
                        std::vector<uint8_t> lpcm(vect.data(), vect.data() + vect.size());
                        BurstUnpacker::lpcmToWav(lpcm, samples, false);
                    }
                    if (samples.empty())
                        continue;
                    BurstUnpacker::unpackBursts(samples, frames, false, nullptr, codec);
                    break;
                }
                if (!frames.empty())
                {
                    CheckStreamRez coded;
                    try
                    {
                        coded = detectTrackReader(frames.data(), static_cast<int>(frames.size()),
                                                  AbstractStreamReader::ContainerType::ctNone, 0, 0);
                    }
                    catch (const VodCoreException&)
                    {
                        // not read as frames: listed as the PCM it is handed on as, below
                    }
                    if (coded.codecInfo.codecID == CODEC_A_AC3 || coded.codecInfo.codecID == CODEC_A_EAC3 ||
                        coded.codecInfo.codecID == CODEC_A_DTS)
                    {
                        trackRez = coded;
                        trackRez.streamDescr += std::string(" ") + BurstUnpacker::LISTED_IN_PCM;
                    }
                }
            }
            // ** ONE PCM TRACK THAT CANNOT BE READ DOES NOT END THE LISTING. ** An LPCM track the reader refuses, as
            // one of a DVD at 44.1 or 32 kHz, ended the listing of the whole file with the reader's message, and no
            // track of it was shown. Such a track is now listed as not supported, with the reason, and the others as
            // they are.
            if (!trackRez.codecInfo.codecID)
            {
                try
                {
                    trackRez =
                        detectTrackReader(vect.data(), static_cast<int>(vect.size()), containerType,
                                          soundDescriptor ? soundDescriptor : acceptedPidMap[itr.first].m_trackType,
                                          itr.first, declared, wholeTracks);
                }
                catch (const VodCoreException& e)
                {
                    // PCM a container hands on as a WAV (DVD LPCM, Matroska A_PCM, the PCM of an MP4 or MOV file)
                    const int type = acceptedPidMap[itr.first].m_trackType;
                    if (type != static_cast<int>(StreamType::AUDIO_LPCM) && type != TRACKTYPE_WAV &&
                        (vect.size() < 4 || memcmp(vect.data(), "RIFF", 4) != 0))
                        throw;
                    trackRez = CheckStreamRez();
                    trackRez.notSupported = e.m_errStr;
                }
            }
            // A TS track no reader found: whether that is because its every packet is scrambled, or because the file
            // carries none of it (see TSDemuxer::packetsRead). It was "Can't detect stream type", which read as if
            // the codec the program map declares, MPEG-2 or AAC, could not be read.
            if (const auto* ts = dynamic_cast<TSDemuxer*>(demuxer.get());
                ts && !trackRez.codecInfo.codecID && trackRez.notSupported.empty())
            {
                int64_t packets = 0, scrambled = 0, damaged = 0;
                if (!ts->packetsRead(itr.first, packets, scrambled, damaged))
                    trackRez.notSupported =
                        wholeTracks ? "no data. The program map names this track, but the file has no packet of it."
                                    : "no data. The program map names this track, but the part of the file read "
                                      "has no packet of it.";
                // Every packet the receiver marks as damaged (transport_error_indicator): their scrambling bits cannot
                // be trusted, so whether the track is encrypted cannot be said
                else if (packets == 0)
                    trackRez.notSupported = "damaged throughout: all " + std::to_string(damaged) +
                                            " packets read are marked damaged by the receiver "
                                            "(transport_error_indicator), so whether the track is scrambled cannot "
                                            "be judged.";
                // Most packets, not all: a recording of an encrypted channel can carry a few packets in the clear (41
                // of 49,707 of a real HD recording), and its track is still unreadable. Packets marked damaged are
                // left out of both counts.
                else if (scrambled * 2 > packets)
                {
                    std::ostringstream what;
                    what << "encrypted, ";
                    if (scrambled == packets)
                        what << "all " << packets;
                    else
                        what << scrambled << " of " << packets;
                    what << " packets read are marked scrambled (transport_scrambling_control)";
                    trackRez.notSupported = what.str();
                }
            }
            warnKindMismatch(unquoted, itr.first, acceptedPidMap[itr.first], declared, trackRez);
            if (!trackRez.codecInfo.programName.empty())
            {
                if (trackRez.codecInfo.programName[0] != 'S')
                    trackRez.delay = demuxer->getTrackDelay(itr.first);
            }
            trackRez.containerNumber = demuxer->getContainerTrackNumber(itr.first);
            trackRez.streamPlace = demuxer->getStreamPlace(itr.first);
            trackRez.trackID = itr.first;
            trackRez.lang = acceptedPidMap[trackRez.trackID].m_lang;
            trackRez.langTag = acceptedPidMap[trackRez.trackID].m_langBCP47;
            if (const auto counted = trackBytes.find(demuxer->getTrackUid(itr.first));
                counted != trackBytes.end() && demuxer->getTrackUid(itr.first) != 0)
                trackRez.sizeBytes = counted->second;
            {
                const auto& srcParams = acceptedPidMap[trackRez.trackID].m_srcParams;
                if (const auto name = srcParams.find("srcname"); name != srcParams.end())
                    trackRez.name = name->second;
                if (const auto flags = srcParams.find("srcflags"); flags != srcParams.end())
                    trackRez.flags = flags->second;
                if (const auto id = srcParams.find("srccodecid"); id != srcParams.end())
                    trackRez.codecId = id->second;
                // What the container says it cannot give is not guessed from its bytes: an encrypted MP4 video track
                // was listed as Opus and its audio as the codec it had, from noise
                if (const auto what = srcParams.find("srcnotsupported"); what != srcParams.end())
                {
                    trackRez.notSupported = what->second;
                    trackRez.codecInfo = CodecInfo();
                    trackRez.streamDescr.clear();
                }
                if (const auto why = srcParams.find("srcleftout"); why != srcParams.end())
                    trackRez.leftOut = why->second;
            }
            // ASS, SSA and WebVTT from a Matroska file go through the SRT reader, which called every one of them
            // "SRT text subtitles". The listing names what the file holds. Stream type and Stream ID stay SRT and
            // S_TEXT/UTF8: the window and the meta file take the track by those.
            if (trackRez.codecInfo.programName == aribCodecInfo.programName)
            {
                const TrackInfo& arib = acceptedPidMap[itr.first];
                std::ostringstream descr;
                descr << "ARIB captions" << (arib.m_dataComponentId == 0x0012 ? " of the 1seg service" : "");
                // a file without a PAT has no PMT to give the tag (TSDemuxer::getTrackList)
                if (const auto* ts = dynamic_cast<TSDemuxer*>(demuxer.get()); !ts || !ts->tracksFromPesHeaders())
                    descr << ", component tag 0x" << std::hex << arib.m_componentTag;
                trackRez.streamDescr = descr.str();
            }
            if (trackRez.codecInfo.codecID == CODEC_S_SRT)
            {
                if (const auto* ts = dynamic_cast<TSDemuxer*>(demuxer.get()); ts && ts->isTextStPid(itr.first))
                {
                    trackRez.streamDescr = "TextST text subtitles";
                    trackRez.delay = textStClipShift(unquoted);
                    // All the discs read are in UTF-8, code 1 of the clip information; another code is not converted
                    if (clpiParsed)
                        if (const auto info = clpi.m_streamInfo.find(itr.first);
                            info != clpi.m_streamInfo.end() && info->second.character_code != 1)
                            LTRACE(LT_WARN, 2,
                                   "Warning: track " << itr.first << " of " << unquoted
                                                     << " has text in character code "
                                                     << static_cast<int>(info->second.character_code)
                                                     << ", which is not UTF-8. Its letters may come out wrong.");
                }
                const std::string& id = trackRez.codecId;
                if (id == kCodecS_TEXT_ASS)
                    trackRez.streamDescr = "ASS text subtitles";
                else if (id == kCodecS_TEXT_SSA)
                    trackRez.streamDescr = "SSA text subtitles";
                else if (id == kCodecS_TEXT_WEBVTT || isWebmVttText(id))
                    trackRez.streamDescr = "WebVTT text subtitles";
            }
            if (clpiParsed)
            {
                map<int, CLPIStreamInfo>::const_iterator clpiStream = clpi.m_streamInfo.find(itr.first);
                if (clpiStream != clpi.m_streamInfo.end())
                    trackRez.lang = clpiStream->second.language_code;
            }
            trackRez.lang = applyLangCodeStyle(trackRez.lang);

            if (dynamic_cast<TSDemuxer*>(demuxer.get()))
                trackRez.containerStreamType = acceptedPidMap[itr.first].m_trackType;
            trackRez.containerDvbDescriptor = acceptedPidMap[itr.first].m_dvbDescriptor;
            trackRez.containerComponentTag = acceptedPidMap[itr.first].m_componentTag;
            trackRez.containerDataComponentId = acceptedPidMap[itr.first].m_dataComponentId;

            if (strStartWith(trackRez.codecInfo.programName, "A_") && dynamic_cast<TSDemuxer*>(demuxer.get()))
            {
                if (trackRez.trackID >= 0x1A00)
                    trackRez.isSecondary = true;
            }

            // If video stream description lacks FPS or says "not found", try to get it from the container
            if (strStartWith(trackRez.codecInfo.programName, "V_"))
            {
                const size_t fpsNotFoundPos = trackRez.streamDescr.find("Frame rate: not found");
                const bool hasFpsField = trackRez.streamDescr.find("Frame rate:") != string::npos;
                if (fpsNotFoundPos != string::npos || !hasFpsField)
                {
                    double containerFps = correctFps(demuxer->getTrackFps(itr.first));
                    // A stream that names no rate in a transport stream: the times of its pictures, as the mux takes
                    // them. A field coded stream, whose times may be those of its fields, gets a rate only where the
                    // demuxer can tell its fields from its frames (H.264); an interlaced one coded as frames (MBAFF)
                    // has the time of a frame for each picture.
                    const size_t res = trackRez.streamDescr.find("Resolution: ");
                    const size_t scan =
                        res == string::npos ? res : trackRez.streamDescr.find_first_not_of("0123456789:x", res + 12);
                    const bool interlaced = scan != string::npos && trackRez.streamDescr[scan] == 'i';
                    if (containerFps <= 0.0)
                        containerFps =
                            correctFps(demuxer->getTrackPacketFps(itr.first, interlaced && !trackRez.framesOnly));
                    if (containerFps > 0.0)
                    {
                        if (fpsNotFoundPos != string::npos)
                            trackRez.streamDescr.replace(fpsNotFoundPos, 21,
                                                         "Frame rate: " + doubleToStr(containerFps));
                        else
                            trackRez.streamDescr += "  Frame rate: " + doubleToStr(containerFps);
                    }
                }
            }

            if (strStartWith(trackRez.codecInfo.programName, "V_"))
                addTrack(Vstreams, trackRez);
            else
                addTrack(streams, trackRez);
        }
        chapters = demuxer->getChapters();
        if (calcDuration)
        {
            fileDuration = demuxer->getFileDurationNano();
            // Where a join would put the file after this one (see getChapters).
            if (!demuxer->getVideoSpanNano(videoStart, videoEnd))
                videoStart = videoEnd = 0;
        }
        if (const auto mkv = dynamic_cast<MatroskaDemuxer*>(demuxer.get()))
            writingApp = mkv->writingApplication();
        // A Matroska file played by its ordered edition or with the files linked after it is muxed as that timeline,
        // so its length, its marks and its video span are the timeline's: the window takes the chapters it writes
        // into the meta from the marks.
        if (dynamic_cast<MatroskaDemuxer*>(demuxer.get()))
        {
            std::string how;
            const std::vector<MatroskaPlayPart> parts = MatroskaDemuxer::playTimeline(fileName, how);
            if (!parts.empty())
            {
                LTRACE(LT_INFO, 2, "Plays as: " << how);
                chapters.clear();
                if (parts.front().range.startNs >= 0)
                {
                    int64_t length = 0;
                    for (const MatroskaPlayPart& part : parts)
                    {
                        chapters.emplace_back(part.range.offsetNs, part.range.name);
                        length = part.range.offsetNs;
                    }
                    // the end of the last part: the timeline's length as playTimeline added it up
                    const JoinRange& last = parts.back().range;
                    MatroskaDemuxer lastPart(readManager);
                    lastPart.openFile(parts.back().file);
                    const int64_t lastEnd = last.endNs != INT64_MAX ? last.endNs : lastPart.getFileDurationNano();
                    length += (std::max)(int64_t{0}, lastEnd - last.startNs);
                    fileDuration = length;
                    videoStart = 0;
                    videoEnd = length;
                }
                else
                {
                    std::vector<std::string> files;
                    for (const MatroskaPlayPart& part : parts) files.push_back(part.file);
                    int64_t end = 0;
                    chapters = joinedMatroskaChapters(readManager, files, &end);
                    if (end > 0)
                    {
                        fileDuration = end - videoStart;
                        videoEnd = end;
                    }
                }
            }
        }
    }
    else
    {
        File file;
        containerType = AbstractStreamReader::ContainerType::ctNone;
        if (!file.open(fileName.c_str(), File::ofRead))
            return {};
        auto tmpBuffer = std::make_unique<uint8_t[]>(DETECT_STREAM_BUFFER_SIZE);
        int len = file.read(tmpBuffer.get(), DETECT_STREAM_BUFFER_SIZE);
        if (fileExt == "sup")
            containerType = AbstractStreamReader::ContainerType::ctSUP;
        else if (fileExt == "pcm" || fileExt == "lpcm" || fileExt == "wav" || fileExt == "w64")
            containerType = AbstractStreamReader::ContainerType::ctLPCM;
        // A WebVTT file is read by the SRT reader (SRTStreamReader::skipNonCueLine); it was listed as "Can't detect"
        else if (fileExt == "srt" || fileExt == "vtt")
            containerType = AbstractStreamReader::ContainerType::ctSRT;
        // A WAV of a DTS music CD holds DTS as 16-bit PCM at 44.1 kHz, 14 bits of the stream to a word: read as PCM, it
        // was refused for its rate. Such a file is listed as the DTS it holds, below.
        const DTSStreamReader::WordForm wavDts =
            containerType == AbstractStreamReader::ContainerType::ctLPCM && len > 0
                ? DTSStreamReader::wordFormAt(tmpBuffer.get(), tmpBuffer.get() + len)
                : DTSStreamReader::WordForm::unknown;
        using WavAc3 = BurstUnpacker::WavForm;
        int wavData = 0;
        const WavAc3 wavAc3 = containerType == AbstractStreamReader::ContainerType::ctLPCM && len > 0 &&
                                      wavDts == DTSStreamReader::WordForm::unknown
                                  ? BurstUnpacker::wavForm(tmpBuffer.get(), len, wavData)
                                  : WavAc3::none;
        CheckStreamRez trackRez;
        // ** DTS PACKED FOR A DIGITAL OUTPUT INSIDE A WAV. ** A WAVE file whose samples hold DTS in bursts, as a
        // capture of S/PDIF or HDMI holds it, was listed as LPCM and muxed as such, which plays as noise: only AC-3
        // and E-AC-3 were taken out of bursts. It is listed as the DTS it holds, from its frames, as the reader of a
        // mux reads it.
        CheckStreamRez packedDts;
        if (int dtsData = 0;
            wavAc3 == WavAc3::none && containerType == AbstractStreamReader::ContainerType::ctLPCM && len > 0 &&
            BurstUnpacker::wavForm(tmpBuffer.get(), len, dtsData, nullptr, BurstUnpacker::Codec::dts) == WavAc3::bursts)
        {
            std::vector<uint8_t> in(tmpBuffer.get() + dtsData, tmpBuffer.get() + len), frames;
            BurstUnpacker::unpackBursts(in, frames, false, nullptr, BurstUnpacker::Codec::dts);
            try
            {
                packedDts = detectTrackReader(frames.data(), static_cast<int>(frames.size()),
                                              AbstractStreamReader::ContainerType::ctNone, 0, 0);
            }
            catch (const VodCoreException&)
            {
                // not read as frames: listed as the samples it is stored as, below
            }
        }
        const bool wavDtsBursts = packedDts.codecInfo.codecID == CODEC_A_DTS;
        // An .mnu file that begins with an IG record; any other .mnu file is detected by its data, as files of other
        // names are
        const CheckStreamRez ig =
            fileExt == "mnu" ? IGStreamReader::checkStream(tmpBuffer.get(), len) : CheckStreamRez();
        if (ig.codecInfo.codecID)
            trackRez = ig;
        else if (wavDtsBursts)
        {
            trackRez = packedDts;
            trackRez.streamDescr += std::string(" ") + BurstUnpacker::LISTED_IN_WAV;
        }
        else if (wavAc3 == WavAc3::bursts)
        {
            // listed as the reader of a mux reads it: its frames, taken out of the bursts
            std::vector<uint8_t> in(tmpBuffer.get() + wavData, tmpBuffer.get() + len), frames;
            BurstUnpacker::unpackBursts(in, frames, false);
            trackRez = detectTrackReader(frames.data(), static_cast<int>(frames.size()),
                                         AbstractStreamReader::ContainerType::ctNone, 0, 0);
            if (trackRez.codecInfo.programName.empty())
                THROW(ERR_SOURCE, fileName << " holds coded sound packed for a digital audio output (IEC 61937) in "
                                           << "the samples of a WAVE file, and its frames could not be read as AC-3 "
                                           << "or E-AC-3. Read as samples it would be noise.")
            trackRez.streamDescr += std::string(" ") + BurstUnpacker::LISTED_IN_WAV;
        }
        else if (wavAc3 == WavAc3::frames)
            trackRez = detectTrackReader(tmpBuffer.get() + wavData, len - wavData,
                                         AbstractStreamReader::ContainerType::ctNone, 0, 0);
        else if (wavDts == DTSStreamReader::WordForm::unknown)
            trackRez = detectTrackReader(tmpBuffer.get(), len, containerType, 0, 0);
        else if (wavDts == DTSStreamReader::WordForm::be16)
            trackRez = detectTrackReader(tmpBuffer.get(), len, AbstractStreamReader::ContainerType::ctNone, 0, 0);
        else
            trackRez.codecInfo.codecID = CODEC_A_DTS;  // listed below from its frames
        // DTS in 16-bit little-endian words, or 14 bits to a word, as on a DTS music CD: listed as the reader of a mux
        // reads it, in 16-bit big-endian words. A little-endian stream was "Can't detect stream type", and a 14-bit one
        // was listed but muxed as it was.
        if (len > 0 && !wavDtsBursts &&
            (trackRez.codecInfo.programName.empty() || trackRez.codecInfo.codecID == CODEC_A_DTS))
            if (const auto form = DTSStreamReader::wordFormAt(tmpBuffer.get(), tmpBuffer.get() + len);
                form != DTSStreamReader::WordForm::unknown && form != DTSStreamReader::WordForm::be16)
            {
                std::vector<uint8_t> in(tmpBuffer.get(), tmpBuffer.get() + len), out;
                DTSStreamReader::toBigEndian16(form, in, out, true);
                CheckStreamRez words = detectTrackReader(out.data(), static_cast<int>(out.size()),
                                                         AbstractStreamReader::ContainerType::ctNone, 0, 0);
                if (words.codecInfo.codecID == CODEC_A_DTS)
                {
                    words.streamDescr += form == DTSStreamReader::WordForm::le16 ? " (stored little-endian"
                                                                                 : " (stored 14 bits to a word";
                    words.streamDescr += wavDts != DTSStreamReader::WordForm::unknown ? ", in a WAV)" : ")";
                    trackRez = words;
                }
            }

        if (strStartWith(trackRez.codecInfo.programName, "V_"))
            addTrack(Vstreams, trackRez);
        else
            addTrack(streams, trackRez);
    }
    // The subtitle streams of a DVD title whose first subtitle comes after the part read here, as a commentary's often
    // does: the IFO file names them, and they were left out of the listing. Their languages come from it too.
    if (containerType == AbstractStreamReader::ContainerType::ctVOB ||
        containerType == AbstractStreamReader::ContainerType::ctEVOB)
    {
        bool added = false;
        for (const auto& [track, lang] : dvdSubtitleTracks(unquoted))
        {
            const std::string code = iso639FromBcp47(lang);
            // a track found in the file takes the language of the disc as well
            const auto found = std::find_if(streams.begin(), streams.end(),
                                            [t = track](const CheckStreamRez& r) { return r.trackID == t; });
            if (found != streams.end())
            {
                if (found->lang.empty() && !code.empty())
                    found->lang = applyLangCodeStyle(code);
                continue;
            }
            CheckStreamRez trackRez = PGSStreamReader().checkStream(nullptr, 0, containerType, TRACKTYPE_PGS, track);
            trackRez.trackID = track;
            if (!code.empty())
                trackRez.lang = applyLangCodeStyle(code);
            streams.push_back(trackRez);
            added = true;
        }
        if (added)
            std::stable_sort(streams.begin(), streams.end(),
                             [](const CheckStreamRez& a, const CheckStreamRez& b) { return a.trackID < b.trackID; });
    }
    Vstreams.insert(Vstreams.end(), streams.begin(), streams.end());

    DetectStreamRez rez;
    rez.chapters = chapters;
    rez.fileDurationNano = fileDuration;
    rez.videoStartNano = videoStart;
    rez.videoEndNano = videoEnd;
    rez.writingApp = writingApp;
    rez.noTracksReason = noTracksReason;
    rez.streams = Vstreams;
    return rez;
}

void METADemuxer::addTrack(vector<CheckStreamRez>& rez, CheckStreamRez trackRez)
{
    if (trackRez.codecInfo.codecID == h264DepCodecInfo.codecID && trackRez.multiSubStream)
    {
        // split combined MVC/AVC track to substreams
        trackRez.subTrack = 1;  // the dependent view, which is what this codec id names
        rez.push_back(trackRez);

        trackRez.codecInfo = h264CodecInfo;
        trackRez.subTrack = 2;
        const size_t postfixPos = trackRez.streamDescr.find("3d-pg");
        if (postfixPos != string::npos)
            trackRez.streamDescr = trackRez.streamDescr.substr(0, postfixPos);

        rez.push_back(trackRez);
    }
    // A stream file of its own (no track number) is not split: nothing can take its layers apart on a meta line, as
    // SubTrackFilter needs the demuxer of a container, and the two rows were refused, each of them, for subTrack=
    // without track= (#58). It is listed as one track, and the mux says how to make the layers two tracks.
    else if (trackRez.codecInfo.codecID == hevcCodecInfo.codecID && trackRez.multiSubStream && trackRez.trackID != 0)
    {
        // A dual layer Dolby Vision disc stored as ONE Matroska track: the base layer, the
        // enhancement layer wrapped in unspecified NALs, and one RPU per picture. Listing it as
        // two entries is what lets it be separated again without hand writing a meta file, since
        // the interface already turns a sub track number into subTrack= on its own.
        //
        // BEWARE THE ORDER. The numbering above names the DEPENDENT view 1; here 1 is the BASE
        // layer, which is the opposite way round. Getting it wrong swaps the layers and authors a
        // disc with the enhancement layer as the picture, and nothing downstream would notice.
        const std::string full = trackRez.streamDescr;
        const size_t dvPos = full.find(" Dolby Vision");

        trackRez.subTrack = HevcDolbyVisionFilter::BL_SUB_TRACK;
        // The base layer alone carries neither the RPU nor the enhancement layer, so it must not
        // keep a description that claims them.
        if (dvPos != std::string::npos)
            trackRez.streamDescr = full.substr(0, dvPos);
        trackRez.streamDescr += " (base layer)";
        rez.push_back(trackRez);

        trackRez.subTrack = HevcDolbyVisionFilter::EL_SUB_TRACK;
        // Described from the ENHANCEMENT layer's own parameter sets when the reader found them,
        // because the two layers are different pictures and `full` is the base layer's: a profile
        // 7 disc pairs 3840x2160 with 1920x1080. Falls back to `full` when they were not found,
        // which is what this always showed.
        const std::string& elFull = trackRez.elStreamDescr.empty() ? full : trackRez.elStreamDescr;
        trackRez.streamDescr = elFull + " (enhancement layer)";
        rez.push_back(trackRez);
    }
    else
    {
        if (trackRez.codecInfo.codecID == hevcCodecInfo.codecID && trackRez.trackID == 0)
            trackRez.multiSubStream = false;  // a stream file of its own, listed as one track (above)
        rez.push_back(trackRez);
    }
}

// A frame rate in a meta file may be written either way round: 23.976 or 24000/1001. Only the
// decimal used to work. strToDouble stops at the slash, so the fraction became its numerator and
// a disc asked for 24000/1001 was built at 24000 frames a second, silently.
//
// The window has always split the fraction itself, which is why this only ever caught a meta
// written by hand.
//
// The same was still true of every other way to write it: fps=24000:1001 was 24000 frames a second, fps=23,976 was 23,
// and fps=abc was 0, all without a word. A frame rate is now a number with an optional decimal point, or a fraction
// written with "/" or ":", above 0 and up to 1000; anything else is refused.
static double parseFpsValue(const std::string& text)
{
    const std::string t = trimStr(text);
    auto number = [](const std::string& s, double& value)
    {
        if (s.empty() || s.find_first_not_of("0123456789.") != std::string::npos ||
            std::count(s.begin(), s.end(), '.') > 1 || s.find_first_of("0123456789") == std::string::npos)
            return false;
        value = strToDouble(s.c_str());
        return true;
    };
    double fps = 0;
    const size_t bar = t.find_first_of("/:");
    bool ok;
    if (bar == std::string::npos)
        ok = number(t, fps);
    else
    {
        double num = 0, den = 0;
        ok = number(t.substr(0, bar), num) && number(t.substr(bar + 1), den) && den > 0;
        if (ok)
            fps = num / den;
    }
    // At least one picture a second: fps=0.001 was taken, and a picture every 1000 s passes the 26.5 hour clock of a
    // transport stream after 96 pictures, where the times wrap round
    if (!ok || !(fps >= 1) || fps > 1000)
        THROW(ERR_USAGE, "fps=" << text
                                << " is not a frame rate. Write it as a number such as 25 or 23.976, or as a fraction "
                                   "such as 24000/1001, from 1 up to 1000.")
    return fps;
}

// stretch= of an audio track: a number with an optional decimal point, or a fraction written with "/", such as 25/24.
// Only a 0 below the bar was refused: stretch=0 and text such as abc gave every frame the same time, stretch=-1 made
// the times run backwards and stretch=1000 spread 10 s of sound over 2.7 hours, all without a word. The factor is meant
// for the gap between two frame rates (25/24, 24000/25025), so it is kept from 0.5 up to 2.
static double parseStretchValue(const std::string& text)
{
    const std::string t = trimStr(text);
    auto number = [](const std::string& s, double& value)
    {
        if (s.empty() || s.find_first_not_of("0123456789.") != std::string::npos ||
            std::count(s.begin(), s.end(), '.') > 1 || s.find_first_of("0123456789") == std::string::npos)
            return false;
        value = strToDouble(s.c_str());
        return true;
    };
    double stretch = 0;
    const size_t bar = t.find('/');
    bool ok;
    if (bar == std::string::npos)
        ok = number(t, stretch);
    else
    {
        double num = 0, den = 0;
        ok = number(t.substr(0, bar), num) && number(t.substr(bar + 1), den);
        if (ok && den == 0.0)
            THROW(ERR_USAGE, "Second argument at stretch parameter can not be 0")
        if (ok)
            stretch = num / den;
    }
    if (!ok || !(stretch >= 0.5) || stretch > 2.0)
        THROW(ERR_USAGE, "stretch=" << text
                                    << " is not a factor tsMuxeR can stretch the sound by. Write it as a number such "
                                       "as 1.04 or as a fraction such as 25/24, from 0.5 up to 2.")
    return stretch;
}

// video-width= and video-height= of a subtitle track: a whole number of pixels. A negative size wrapped round to a
// large one (-720 became 64816, and the subtitles were drawn for 1920x1080), and text such as abc was read as 0, both
// in silence.
static uint16_t parsePictureSize(const char* name, const std::string& text)
{
    const std::string t = trimStr(text);
    const bool digits = !t.empty() && t.size() <= 5 && t.find_first_not_of("0123456789") == std::string::npos;
    const long value = digits ? strtol(t.c_str(), nullptr, 10) : 0;
    if (value < 1 || value > 65535)
        THROW(ERR_USAGE, name << "=" << text
                              << " is not a picture size. Write the size of the video in pixels, a whole number "
                                 "from 1 up to 65535, such as 1920.")
    return static_cast<uint16_t>(value);
}

// Subtitles are drawn on the picture that subtitles have on a disc for the video's width and frame rate, as they always
// were. Where that picture has fewer lines than the video (720x576 at 23.976 fps gets 720x480, portrait video
// 1280x720, 720x1080 gets 720x576) a player stretches the subtitles over the video, and that happened without a word.
// Video wider than 1920 is left out: on a UHD disc the subtitles are 1920x1080 by rule.
static void warnSubtitleCanvas(const std::string& what, const uint16_t width, const uint16_t height, const double fps)
{
    uint16_t canvasWidth = 0;
    uint16_t canvasHeight = 0;
    text_subtitles::TextToPGSConverter::enlargeCrop(width, height, fps, &canvasWidth, &canvasHeight);
    if (width <= 1920 && height > canvasHeight + 8)
        LTRACE(LT_WARN, 2,
               "Warning: " << what << " are drawn on a picture of " << canvasWidth << "x" << canvasHeight
                           << ", the size subtitles have on a disc for video " << width << " pixels wide at " << fps
                           << " fps. The video is " << width << "x" << height
                           << ", so a player stretches the subtitles over it.");
}

// fadein-time= and fadeout-time=: seconds, 0 or more. A negative fade made the subtitle invisible for all of its time,
// and text such as abc was taken as no fade, both in silence.
static float parseFadeTime(const char* name, const std::string& text)
{
    const std::string t = trimStr(text);
    const bool number = !t.empty() && t.find_first_not_of("0123456789.") == std::string::npos &&
                        std::count(t.begin(), t.end(), '.') <= 1 && t.find_first_of("0123456789") != std::string::npos;
    const double value = number ? strToDouble(t.c_str()) : -1.0;
    if (!(value >= 0.0) || value > 86400.0)
        THROW(ERR_USAGE,
              name << "=" << text << " is not a fade time. Write it in seconds, from 0 up to 86400, such as 0.25.")
    return static_cast<float>(value);
}

// font-size=, font-border= and line-spacing= of a drawn text subtitle. A font size of 0 or less drew nothing to see
// and the mux said it had succeeded; a negative border drew the outline wrong and a negative spacing drew the lines
// over each other; text such as abc was read as 0. All of them in silence. A size is a whole number of pixels from 1; a
// border and a spacing are numbers from 0.
static double parseFontNumber(const char* name, const std::string& text, const bool size)
{
    const std::string t = trimStr(text);
    const bool number = !t.empty() && t.size() <= 9 &&
                        t.find_first_not_of(size ? "0123456789" : "0123456789.") == std::string::npos &&
                        std::count(t.begin(), t.end(), '.') <= 1 && t.find_first_of("0123456789") != std::string::npos;
    const double value = number ? strToDouble(t.c_str()) : -1.0;
    if (!(value >= (size ? 1.0 : 0.0)))
    {
        if (size)
            THROW(ERR_USAGE, name << "=" << text
                                  << " is not a font size. Write the size in pixels, a whole number from 1, such as "
                                     "48.")
        THROW(ERR_USAGE, name << "=" << text << " is not a number of 0 or more, such as "
                              << (std::string(name) == "line-spacing" ? "1.2." : "2."))
    }
    return value;
}

// 3d-plane=: the number of a plane (offset sequence) of the MVC video, a whole number from 0, or 255 for none, which
// the window writes for "zero". Read as a byte, 300 became plane 44, abc and 1.5 planes 0 and 1, and -1 no plane, all
// without a word. Whether the MVC video has the plane is checked once every line is read (checkSubtitlePlanes).
uint8_t METADemuxer::parse3dPlane(const std::string& text)
{
    const std::string t = trimStr(text);
    const bool digits = !t.empty() && t.size() <= 3 && t.find_first_not_of("0123456789") == std::string::npos;
    const long value = digits ? strtol(t.c_str(), nullptr, 10) : -1;
    if (value < 0 || value > 255)
        THROW(ERR_USAGE, "3d-plane=" << text
                                     << " is not a 3D plane. Write the number of a plane of the MVC video, a whole "
                                        "number from 0 (its listing gives how many it has as 3d-pg-planes), or 255 "
                                        "for none.")
    return static_cast<uint8_t>(value);
}

// font-color=: 0xAARRGGBB or xAARRGGBB in hexadecimal, #RRGGBB or #AARRGGBB as in a <font color=> tag, or a decimal
// number. A value in no such form was read as 0: #FF0000 and FF0000 drew black text, without a word. Without 0x, x or
// # a value is decimal, as it always was, so FF0000 is refused rather than guessed.
static uint32_t parseFontColor(const std::string& text)
{
    const std::string t = trimStr(unquoteStr(trimStr(text)));
    bool ok;
    uint64_t value = 0;
    size_t prefix = 0;
    if (t.size() >= 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X'))
        prefix = 2;
    else if (!t.empty() && (t[0] == 'x' || t[0] == 'X' || t[0] == '#'))
        prefix = 1;
    if (prefix)
    {
        const std::string hex = t.substr(prefix);
        ok = !hex.empty() && hex.size() <= 8 && (t[0] != '#' || hex.size() == 6 || hex.size() == 8) &&
             std::all_of(hex.begin(), hex.end(), [](const unsigned char c) { return isxdigit(c) != 0; });
        if (ok)
            value = strtoull(hex.c_str(), nullptr, 16);
    }
    else
    {
        ok = !t.empty() && t.size() <= 10 && t.find_first_not_of("0123456789") == std::string::npos;
        if (ok)
            value = strtoull(t.c_str(), nullptr, 10);
        ok = ok && value <= 0xFFFFFFFFu;
    }
    if (!ok)
        THROW(ERR_USAGE, "font-color=" << text
                                       << " is not a colour. Write it in hexadecimal as 0xRRGGBB or #RRGGBB, such "
                                          "as 0xFF0000 for red, with the alpha in front as 0xAARRGGBB, or as a "
                                          "decimal number.")
    return static_cast<uint32_t>(value);
}

// Whether the container file declares its track pid as AV1 (TrackInfo::m_av1Declared): a transport stream, Matroska or
// MP4 file. Its track list is read by a demuxer of its own, as the mux has not begun. Asked only for a line that names
// V_AV1: so a track of a transport stream whose program map says nothing of its codec (stream type 0x06 without any
// descriptor, as some muxers write AV1) counts as declared too, by the word of the meta line (#57). A track with any
// descriptor, or a stream type of its own, does not.
bool METADemuxer::containerDeclaresAv1(const std::string& fileName, const int pid) const
{
    const std::string ext = strToUpperCase(extractFileExt(fileName));
    std::unique_ptr<AbstractDemuxer> demuxer;
    if (ext == "TS" || ext == "M2TS" || ext == "MTS" || ext == "M2T")
        demuxer = std::make_unique<TSDemuxer>(m_readManager, "");
    else if (ext == "MKV" || ext == "MK3D" || ext == "WEBM")
        demuxer = std::make_unique<MatroskaDemuxer>(m_readManager);
    else if (ext == "MP4" || ext == "MOV" || ext == "M4V")
        demuxer = std::make_unique<MovDemuxer>(m_readManager);
    else
        return false;
    std::map<int32_t, TrackInfo> tracks;
    try
    {
        demuxer->openFile(fileName);
        demuxer->getTrackList(tracks);
    }
    catch (const VodCoreException&)
    {
        return false;  // the mux itself says what is wrong with the file
    }
    const auto track = tracks.find(pid);
    return track != tracks.end() && (track->second.m_av1Declared || track->second.m_bareTrack);
}

CheckStreamRez METADemuxer::detectTrackReader(uint8_t* tmpBuffer, int len,
                                              AbstractStreamReader::ContainerType containerType, int containerDataType,
                                              int containerStreamIndex, const DeclaredKind declared,
                                              const bool wholeTrack)
{
    CheckStreamRez rez;

    if (containerDataType == TRACKTYPE_ARIB)
    {
        rez.codecInfo = aribCodecInfo;
        rez.streamDescr = "ARIB captions";
        return rez;
    }

    auto pgsReader = std::make_unique<PGSStreamReader>();
    rez = pgsReader->checkStream(tmpBuffer, len, containerType, containerDataType, containerStreamIndex);
    if (rez.codecInfo.codecID)
        return rez;

    auto srtReader = std::make_unique<SRTStreamReader>();
    rez = srtReader->checkStream(tmpBuffer, len, containerType, containerDataType, containerStreamIndex);
    if (rez.codecInfo.codecID)
        return rez;

    if (len == 0)
        return rez;

    // VP8 and VP9 are known only by the name a Matroska source gives them: neither has start codes or any mark of its
    // own. Their reader is the only one asked. The other probes found an AV1 sequence header in VP8 and VP9 frames
    // and listed both as AV1, with a made up picture size, and a mux wrote them out as such.
    if (containerDataType == TRACKTYPE_VP8 || containerDataType == TRACKTYPE_VP9)
        return VpxStreamReader(containerDataType == TRACKTYPE_VP9).checkStream(tmpBuffer, len);
    // An IVF file, the elementary file of VP8, VP9 and AV1, says what it holds in its header.
    if (len >= 32 && memcmp(tmpBuffer, "DKIF", 4) == 0)
    {
        for (const bool vp9 : {false, true})
            if (rez = VpxStreamReader(vp9).checkStream(tmpBuffer, len); rez.codecInfo.codecID)
                return rez;
        if (memcmp(tmpBuffer + 8, "AV01", 4) == 0)
            return AV1StreamReader().checkStream(tmpBuffer, len);
    }
    // Vorbis the same way: its packets have no sync code to find.
    if (containerDataType == TRACKTYPE_VORBIS)
        return VorbisStreamReader().checkStream(tmpBuffer, len, containerType, containerDataType, containerStreamIndex);
    if (containerDataType == TRACKTYPE_ALAC)
        return AlacStreamReader().checkStream(tmpBuffer, len, containerType, containerDataType, containerStreamIndex);
    if (containerDataType == TRACKTYPE_WAVPACK)
        return WavpackStreamReader().checkStream(tmpBuffer, len, containerType, containerDataType,
                                                 containerStreamIndex);
    // MPEG-4 Part 2 and ProRes from an MP4 file: the MP4 reader says what they are, and their data has no mark of
    // its own another probe could take for something else
    if (containerDataType == TRACKTYPE_MP4V || containerDataType == TRACKTYPE_PRORES)
        return VideoCopyStreamReader::checkStream(tmpBuffer, len, containerDataType == TRACKTYPE_PRORES);

    // The container says what the track is, and that was being thrown away. Every video probe
    // below runs before the MPEG audio one, which is alone among the audio readers in sitting
    // after them, so a track a PMT declares as stream type 0x04 reached the AV1 detector first.
    // On a real broadcast capture that detector found a sequence header inside MP2 audio and
    // answered "AV1, 68x28, Profile 1, Level 30": a confident wrong answer with a resolution
    // attached, which is worse than refusing.
    //
    // Where the container names MPEG audio, ask that reader first. A declaration that turns out
    // to be wrong still falls through to every probe below, so nothing found before is lost.
    if (containerDataType == static_cast<int>(StreamType::AUDIO_MPEG1) ||
        containerDataType == static_cast<int>(StreamType::AUDIO_MPEG2))
    {
        auto declaredMpegAudio = std::make_unique<MpegAudioStreamReader>();
        rez = declaredMpegAudio->checkStream(tmpBuffer, len, containerType, containerDataType, containerStreamIndex);
        if (rez.codecInfo.codecID)
            return rez;
    }

    // The same for video. Every audio probe below runs before the MPEG-2 video one, and on DVD video in a Matroska
    // the FLAC probe found frames in the picture data by chance: the track was listed and muxed as FLAC (#27). Where
    // the container names a video codec, that reader is asked first; a wrong name still falls through to the rest.
    switch (static_cast<StreamType>(containerDataType))
    {
    case StreamType::VIDEO_MPEG2:
        rez = std::make_unique<MPEG2StreamReader>()->checkStream(tmpBuffer, len);
        break;
    case StreamType::VIDEO_H264:
        rez = std::make_unique<H264StreamReader>()->checkStream(tmpBuffer, len);
        break;
    case StreamType::VIDEO_H265:
        rez = std::make_unique<HEVCStreamReader>()->checkStream(tmpBuffer, len);
        break;
    case StreamType::VIDEO_H266:
        rez = std::make_unique<VVCStreamReader>()->checkStream(tmpBuffer, len);
        break;
    case StreamType::VIDEO_VC1:
        rez = std::make_unique<VC1StreamReader>()->checkStream(tmpBuffer, len);
        break;
    default:
        break;
    }
    if (rez.codecInfo.codecID)
        return rez;

    // ** THE KIND THE CONTAINER DECLARES IS ASKED FIRST. ** The probes ran in one order for every track, sound and
    // pictures interleaved, and the first that answered decided: a transport stream track of stream type 0x87 (E-AC-3)
    // or a Matroska A_EAC3 or A_DTS track could be listed as AV1, one of type 0x82 (DTS) as MPEG-2 video, an A_AC3 or
    // A_DTS track as H.264, and a track of type 0x1B (H.264) as AC-3, DTS or MPEG audio, whenever a probe of the other
    // kind ran first and took the data for its own. The probes of the declared kind now run first, in the order they
    // always ran, so the data still decides within a kind (E-AC-3 under the AC-3 stream type, AC-3 in a track declared
    // AAC). Only when none of them answers are the probes of the other kind asked, as they always were: a declaration
    // that is wrong still finds what it found before, and DetectStreamReader names the mismatch in a warning. Nothing
    // declared (a file of one stream, stream type 0x80, 0x06 without a sound descriptor, a container that gives no
    // type): one pass, as before.
    enum Probe
    {
        LPCM,
        H264,
        DTS,
        AC3,
        MLP,
        AAC,
        FLAC,
        OPUS,
        VC1,
        HEVC,
        VVC,
        MPEG2,
        AV1,
        MPEG_AUDIO
    };
    static constexpr Probe ORDER[] = {LPCM, H264, DTS,  AC3, MLP,   AAC, FLAC,
                                      OPUS, VC1,  HEVC, VVC, MPEG2, AV1, MPEG_AUDIO};
    const auto probe = [&](const Probe p) -> CheckStreamRez
    {
        switch (p)
        {
        case LPCM:
            return std::make_unique<LPCMStreamReader>()->checkStream(tmpBuffer, len, containerType, containerDataType,
                                                                     containerStreamIndex);
        case H264:
        {
            // The probe takes the last unit of its data as cut off unless the data ends the track, so a track of one
            // picture, whose slice is its last unit, was "Can't detect stream type" though a typed line muxes it
            auto h264 = std::make_unique<H264StreamReader>();
            if (wholeTrack)
                h264->setProbeHoldsAll();
            return h264->checkStream(tmpBuffer, len);
        }
        case DTS:
            return std::make_unique<DTSStreamReader>()->checkStream(tmpBuffer, len, containerType, containerDataType,
                                                                    containerStreamIndex);
        case AC3:
            return std::make_unique<AC3StreamReader>()->checkStream(tmpBuffer, len, containerType, containerDataType,
                                                                    containerStreamIndex);
        case MLP:
            return std::make_unique<MLPStreamReader>()->checkStream(tmpBuffer, len, containerType, containerDataType,
                                                                    containerStreamIndex);
        case AAC:
            return std::make_unique<AACStreamReader>()->checkStream(tmpBuffer, len, containerType, containerDataType,
                                                                    containerStreamIndex);
        case FLAC:
            return std::make_unique<FLACStreamReader>()->checkStream(tmpBuffer, len, containerType, containerDataType,
                                                                     containerStreamIndex);
        case OPUS:
            return std::make_unique<OpusStreamReader>()->checkStream(tmpBuffer, len, containerType, containerDataType,
                                                                     containerStreamIndex);
        case VC1:
            return std::make_unique<VC1StreamReader>()->checkStream(tmpBuffer, len);
        case HEVC:
            return std::make_unique<HEVCStreamReader>()->checkStream(tmpBuffer, len);
        case VVC:
            return std::make_unique<VVCStreamReader>()->checkStream(tmpBuffer, len);
        case MPEG2:
            return std::make_unique<MPEG2StreamReader>()->checkStream(tmpBuffer, len);
        case AV1:
            return std::make_unique<AV1StreamReader>()->checkStream(tmpBuffer, len);
        case MPEG_AUDIO:
        default:
            return std::make_unique<MpegAudioStreamReader>()->checkStream(tmpBuffer, len, containerType,
                                                                          containerDataType, containerStreamIndex);
        }
    };
    const auto isVideoProbe = [](const Probe p)
    { return p == H264 || p == VC1 || p == HEVC || p == VVC || p == MPEG2 || p == AV1; };
    for (const bool declaredPass : {true, false})
        for (const Probe p : ORDER)
        {
            const bool ofDeclaredKind =
                declared == DeclaredKind::None || isVideoProbe(p) == (declared == DeclaredKind::Video);
            if (ofDeclaredKind != declaredPass)
                continue;
            rez = probe(p);
            if (rez.codecInfo.codecID)
                return rez;
        }

    auto supReader = std::make_unique<DVBSubStreamReader>();
    rez = supReader->checkStream(tmpBuffer, len, containerType, containerDataType, containerStreamIndex);
    if (rez.codecInfo.codecID)
        return rez;

    return rez;
}

VideoAspectRatio arNameToCode(const string& arName)
{
    if (arName == "9x16" || arName == "16x9" || arName == "9:16" || arName == "16:9")
        return VideoAspectRatio::AR_16_9;
    if (arName == "3:4" || arName == "4:3" || arName == "4x3" || arName == "3x4")
        return VideoAspectRatio::AR_3_4;
    if (arName == "Square" || arName == "VGA" || arName == "1:1" || arName == "1x1" || arName == "1:1 (Square)")
        return VideoAspectRatio::AR_VGA;
    if (arName == "WIDE" || arName == "1x2,21" || arName == "1x2.21" || arName == "1:2.21" || arName == "1:2,21" ||
        arName == "2.21:1" || arName == "2,21:1" || arName == "2.21x1" || arName == "2,21x1")
        return VideoAspectRatio::AR_221_100;
    // Any other value kept the stream's own shape without a word: ar=2.35:1 on a 16:9 stream gave 16:9, as did
    // ar=bogus and ar=0:0. These four are the shapes an MPEG-2 sequence header and a disc can give.
    THROW(ERR_USAGE, "ar=" << arName
                           << " is not an aspect ratio tsMuxeR can give the video. The values are 1:1, 4:3, 16:9 "
                              "and 2.21:1, also written with x, such as 16x9.")
}

// A value the help does not list (pipCorner=Middle, pipScale=2/3) was taken as BottomLeft or as no scale, without a
// word
PIPParams::PipCorner pipCornerFromStr(const std::string& value)
{
    const std::string v = trimStr(strToLowerCase(value));
    if (v == "topleft")
        return PIPParams::PipCorner::TopLeft;
    if (v == "topright")
        return PIPParams::PipCorner::TopRight;
    if (v == "bottomright")
        return PIPParams::PipCorner::BottomRight;
    if (v == "bottomleft")
        return PIPParams::PipCorner::BottomLeft;
    THROW(ERR_USAGE, "pipCorner=" << value
                                  << " is not a corner. The corners are TopLeft, TopRight, BottomRight and "
                                     "BottomLeft.")
}

int pipScaleFromStr(const std::string& value)
{
    const std::string v = trimStr(strToLowerCase(value));

    if (v == "1")
        return 1;
    if (v == "1/2" || v == "0.5")
        return 2;
    if (v == "1/4" || v == "0.25")
        return 3;
    if (v == "1.5")
        return 4;
    if (v == "fullscreen")
        return 5;
    THROW(ERR_USAGE,
          "pipScale=" << value << " is not a scale a disc has. The scales are 1, 1/2, 1/4, 1.5 and fullScreen.")
}

// pipHOffset, pipVOffset and pipLumma were read up to their first other character and written into fields of 12 and 8
// bits, where -1 became 4095 and a pipLumma of 256 became 0, without a word. They are whole numbers within the field.
static int pipNumber(const std::string& name, const std::string& value, const int most, const char* meaning)
{
    const std::string v = trimStr(value);
    if (v.empty() || v.find_first_not_of("0123456789") != std::string::npos || v.size() > 5 ||
        strToInt32(v.c_str()) > most)
        THROW(ERR_USAGE,
              name << "=" << value << " is not " << meaning << ": write a whole number from 0 to " << most << ".")
    return strToInt32(v.c_str());
}

// Whether two names are one existing file, also when they differ in case, slashes or a relative part
static bool sameExistingFile(const std::string& a, const std::string& b)
{
    std::error_code ec;
    const std::filesystem::path pa = pathOfName(a);
    const std::filesystem::path pb = pathOfName(b);
    return std::filesystem::equivalent(pa, pb, ec) && !ec;
}

AbstractStreamReader* METADemuxer::createCodec(const string& codecName, const map<string, string>& addParams,
                                               const std::string& codecStreamName, const bool quiet)
{
    AbstractStreamReader* rez = nullptr;
    // A parameter of the line that is refused below ends the function by an exception, after the reader was made: it
    // was never freed then (a meta line with fps=abc).
    struct FreeOnThrow
    {
        AbstractStreamReader*& reader;
        bool given = false;
        ~FreeOnThrow()
        {
            if (!given)
                delete reader;
        }
    } freeOnThrow{rez};
    if (codecName == "V_MPEG4/ISO/AVC" || codecName == "V_MPEG4/ISO/MVC")
    {
        auto h264Reader = new H264StreamReader();
        rez = h264Reader;
        if (codecName == "V_MPEG4/ISO/MVC")
            h264Reader->setIsSubStream(true);

        auto itr = addParams.find("fps");
        if (itr != addParams.end())
        {
            double fps = parseFpsValue(itr->second);
            fps = correctFps(fps);
            dynamic_cast<H264StreamReader*>(rez)->setFPS(fps);
        }

        itr = addParams.find("delPulldown");
        if (itr != addParams.end())
            dynamic_cast<H264StreamReader*>(rez)->setRemovePulldown(true);

        itr = addParams.find("level");
        if (itr != addParams.end())
            // Rounded after the x10: the cast came first, so level=4.1 gave 4.0 and 5.1 gave 5.0. Only a level H.264
            // defines is taken (Table A-1): level=26 was written as level_idc 260 in a byte, which is 4.
            dynamic_cast<H264StreamReader*>(rez)->setForceLevel(static_cast<uint8_t>(
                checkedLevel(itr->second, "H.264", 10,
                             {10, 11, 12, 13, 20, 21, 22, 30, 31, 32, 40, 41, 42, 50, 51, 52, 60, 61, 62})));
        itr = addParams.find("insertSEI");
        if (itr != addParams.end())
        {
            dynamic_cast<H264StreamReader*>(rez)->setInsertSEI(H264StreamReader::SeiMethod::SEI_InsertAuto);
        }
        itr = addParams.find("autoSEI");
        if (itr != addParams.end())
        {
            dynamic_cast<H264StreamReader*>(rez)->setInsertSEI(H264StreamReader::SeiMethod::SEI_InsertAuto);
        }
        itr = addParams.find("forceSEI");
        if (itr != addParams.end())
        {
            dynamic_cast<H264StreamReader*>(rez)->setInsertSEI(H264StreamReader::SeiMethod::SEI_InsertForce);
        }
        itr = addParams.find("contSPS");
        if (itr != addParams.end())
        {
            dynamic_cast<H264StreamReader*>(rez)->setH264SPSCont(true);
        }
    }
    else if (codecName == "V_MPEGH/ISO/HEVC")
    {
        rez = new HEVCStreamReader();
        auto itr = addParams.find("fps");
        if (itr != addParams.end())
        {
            double fps = parseFpsValue(itr->second);
            fps = correctFps(fps);
            dynamic_cast<HEVCStreamReader*>(rez)->setFPS(fps);
        }
        itr = addParams.find("level");
        if (itr != addParams.end())
        {
            // HEVC counts levels in thirtieths, unlike H.264's tenths: level 5.1 is 153, not 51. Only a level HEVC
            // defines is taken (Table A.8, and 8.5 for a stream without limits): 2.7 was written as 81.
            dynamic_cast<HEVCStreamReader*>(rez)->setForceLevel(static_cast<uint8_t>(
                checkedLevel(itr->second, "HEVC", 30,
                             {30, 60, 63, 90, 93, 120, 123, 150, 153, 156, 180, 183, 186, 189, 210, 213, 216, 255})));
        }
        // Mark an SDR stream as HDR10 on a UHD disc (#6). Only a disc carries the mark; a disc with HEVC video is
        // always a UHD one.
        if (addParams.find("hdr10-override") != addParams.end())
        {
            if (V3_flags & BLURAY_OUT)
                dynamic_cast<HEVCStreamReader*>(rez)->setHdr10Override(true);
            else
            {
                static bool said = false;  // once a run: the track's reader is made more than once
                if (!said)
                    LTRACE(LT_WARN, 2,
                           "Warning: hdr10-override applies to a UHD Blu-ray disc only, and is ignored for this "
                           "output.");
                said = true;
            }
        }
    }
    else if (codecName == "V_MPEGI/ISO/VVC")
    {
        rez = new VVCStreamReader();
        auto itr = addParams.find("fps");
        if (itr != addParams.end())
        {
            double fps = parseFpsValue(itr->second);
            fps = correctFps(fps);
            dynamic_cast<VVCStreamReader*>(rez)->setFPS(fps);
        }
    }
    else if (codecName == "V_AV1")
    {
        rez = new AV1StreamReader();
        auto itr = addParams.find("fps");
        if (itr != addParams.end())
        {
            double fps = parseFpsValue(itr->second);
            fps = correctFps(fps);
            dynamic_cast<AV1StreamReader*>(rez)->setFPS(fps);
        }
    }
    else if (codecName == "V_VP8" || codecName == "V_VP9")
    {
        rez = new VpxStreamReader(codecName == "V_VP9");
        auto itr = addParams.find("fps");
        if (itr != addParams.end())
        {
            double fps = parseFpsValue(itr->second);
            fps = correctFps(fps);
            dynamic_cast<VpxStreamReader*>(rez)->setFPS(fps);
        }
    }
    else if (codecName == "V_MS/VFW/WVC1")
    {
        rez = new VC1StreamReader();
        auto itr = addParams.find("fps");
        if (itr != addParams.end())
        {
            double fps = parseFpsValue(itr->second);
            fps = correctFps(fps);
            dynamic_cast<VC1StreamReader*>(rez)->setFPS(fps);
        }

        itr = addParams.find("delPulldown");
        if (itr != addParams.end())
            dynamic_cast<VC1StreamReader*>(rez)->setRemovePulldown(true);
    }
    else if (codecName == "V_MPEG-2")
    {
        rez = new MPEG2StreamReader();
        auto itr = addParams.find("fps");
        if (itr != addParams.end())
        {
            double fps = parseFpsValue(itr->second);
            fps = correctFps(fps);
            dynamic_cast<MPEG2StreamReader*>(rez)->setFPS(fps);
        }

        itr = addParams.find("ar");
        if (itr != addParams.end())
            dynamic_cast<MPEGStreamReader*>(rez)->setAspectRatio(arNameToCode(itr->second));

        itr = addParams.find("delPulldown");
        if (itr != addParams.end())
            dynamic_cast<MPEG2StreamReader*>(rez)->setRemovePulldown(true);
    }
    else if (codecName == "A_AAC")
        rez = new AACStreamReader();
    else if (codecName == "A_MP3")
        rez = new MpegAudioStreamReader();
    else if (codecName == "S_SUP")
        rez = new DVBSubStreamReader();
    else if (codecName == "A_LPCM")
        rez = new LPCMStreamReader();
    else if (codecName == "A_MLP")
    {
        // down-to-ac3 keeps the AC-3 frames interleaved with the HD ones and drops the HD part; it
        // does not convert anything, and tsMuxeR has no audio encoder. A_MLP is a standalone
        // TrueHD stream, so by construction there is no core to keep. The option used to be
        // accepted here and silently ignored, which is the actual defect.
        // Warn rather than fail. Unlike the DTS Express case, where dropping the extension
        // leaves literally nothing and there is no valid output to produce, here ignoring the
        // option still yields a correct TrueHD track: exactly what the user already had,
        // because the option has always been a no-op on this codec. Failing would break
        // existing meta files for no gain. The defect was that it was ignored SILENTLY.
        // With merge-ac3-track or merge-ac3-file the line names its core itself, and the text below did not fit it.
        const bool mergedCore =
            addParams.find("merge-ac3-track") != addParams.end() || addParams.find("merge-ac3-file") != addParams.end();
        if (addParams.find("down-to-ac3") != addParams.end() && !quiet && mergedCore)
            LTRACE(LT_WARN, 2,
                   "Warning: down-to-ac3 has no effect on an A_MLP track and is being ignored. The TrueHD is "
                   "written together with the AC-3 core that merge-ac3-track or merge-ac3-file names. To keep the "
                   "AC-3 alone, mux that AC-3 on an A_AC3 line of its own instead of this line.");
        else if (addParams.find("down-to-ac3") != addParams.end() && !quiet)
            LTRACE(LT_WARN, 2,
                   "Warning: down-to-ac3 has no effect on an A_MLP track and is being ignored. "
                   "A standalone TrueHD stream has no AC-3 core to keep, and tsMuxeR does not "
                   "encode audio. If this stream came from a Blu-ray it may already carry an "
                   "interleaved core: run tsMuxeR on the file, and if it reports "
                   "\"A_AC3 / AC3 core + TRUE-HD\" then change this line's codec to A_AC3 and "
                   "down-to-ac3 will work. Otherwise encode a companion track externally "
                   "(ffmpeg -i in -c:a ac3 -b:a 640k -ac 6 compat.ac3) and either mux compat.ac3 "
                   "on its own line, or pass merge-ac3-file=\"compat.ac3\" here to keep the "
                   "TrueHD track with a compatible core alongside it.");
        if (mergedCore)
            rez = new TrueHDAC3MergeReader(addParams);
        else
            rez = new MLPStreamReader();
    }
    else if (codecName == "A_FLAC")
        rez = new FLACStreamReader();
    else if (codecName == "A_OPUS")
        rez = new OpusStreamReader();
    else if (codecName == "A_VORBIS")
        rez = new VorbisStreamReader();
    else if (codecName == "A_ALAC")
        rez = new AlacStreamReader();
    else if (codecName == "A_WAVPACK4")
        rez = new WavpackStreamReader();
    else if (codecName == "V_MPEG4/ISO/ASP" || codecName == "V_PRORES")
        rez = new VideoCopyStreamReader(codecName == "V_PRORES");
    else if (codecName == "A_DTS")
    {
        rez = new DTSStreamReader();
        auto itr = addParams.find("down-to-dts");
        if (itr != addParams.end())
            dynamic_cast<DTSStreamReader*>(rez)->setDownconvertToDTS(true);
    }
    else if (codecName == "A_AC3")
    {
        rez = new AC3StreamReader();
        auto itr = addParams.find("down-to-ac3");
        if (itr != addParams.end())
            dynamic_cast<AC3StreamReader*>(rez)->setDownconvertToAC3(true);
    }
    else if (codecName == "S_HDMV/IGS")
        rez = new IGStreamReader();
    else if (codecName == "S_HDMV/PGS")
    {
        rez = new PGSStreamReader();
        // forced-pictures: the forced pictures of the track alone, as a track of its own (pgsForcedFilter.h)
        if (addParams.find("forced-pictures") != addParams.end())
            dynamic_cast<PGSStreamReader*>(rez)->setForcedOnly(true);
        auto itr = addParams.find("bottom-offset");
        if (itr != addParams.end())
            dynamic_cast<PGSStreamReader*>(rez)->setBottomOffset(strToInt32(itr->second.c_str()));

        itr = addParams.find("3d-plane");
        if (itr != addParams.end())
            dynamic_cast<PGSStreamReader*>(rez)->setOffsetId(parse3dPlane(itr->second));

        double fps = 0.0;
        uint16_t width = 0;
        uint16_t height = 0;
        itr = addParams.find("fps");
        if (itr != addParams.end())
            fps = parseFpsValue(itr->second);
        itr = addParams.find("video-width");
        if (itr != addParams.end())
            width = parsePictureSize("video-width", itr->second);
        itr = addParams.find("video-height");
        if (itr != addParams.end())
            height = parsePictureSize("video-height", itr->second);
        // One of the two alone gave a picture to draw into of no size at all, which was then written to
        if ((width == 0) != (height == 0))
            THROW(ERR_USAGE, "video-width and video-height go together on a line: "
                                 << (width == 0 ? "video-width" : "video-height")
                                 << " is missing. They are the size of the video the subtitles are drawn for.")
        dynamic_cast<PGSStreamReader*>(rez)->setVideoInfo(width, height, fps);
        itr = addParams.find("font-border");
        if (itr != addParams.end())
            dynamic_cast<PGSStreamReader*>(rez)->setFontBorder(strToInt32(itr->second.c_str()));
    }
    else if (codecName == "S_TEXT/UTF8")
    {
        auto srtReader = new SRTStreamReader();
        rez = srtReader;
        text_subtitles::Font font;
        uint16_t srtWidth = 0, srtHeight = 0;
        double fps = 0.0;
        text_subtitles::TextAnimation animation;
        for (const auto& addParam : addParams)
        {
            if (addParam.first == "font-name")
            {
                font.m_name = unquoteStr(addParam.second);
            }
            else if (addParam.first == "font-size")
                font.m_size = static_cast<int>(parseFontNumber("font-size", addParam.second, true));
            else if (addParam.first == "font-bold")
                font.m_opts |= text_subtitles::Font::BOLD;
            else if (addParam.first == "font-italic")
                font.m_opts |= text_subtitles::Font::ITALIC;
            else if (addParam.first == "font-underline")
                font.m_opts |= text_subtitles::Font::UNDERLINE;
            else if (addParam.first == "font-strike-out")
                font.m_opts |= text_subtitles::Font::STRIKE_OUT;
            else if (addParam.first == "font-color")
            {
                font.m_color = parseFontColor(addParam.second);
                if ((font.m_color & 0xff000000u) == 0)
                    font.m_color |= 0xff000000u;
            }
            else if (addParam.first == "line-spacing")
                font.m_lineSpacing = static_cast<float>(parseFontNumber("line-spacing", addParam.second, false));
            else if (addParam.first == "font-charset")
                font.m_charset = strToInt32(addParam.second.c_str());
            else if (addParam.first == "font-border")
                font.m_borderWidth = static_cast<float>(parseFontNumber("font-border", addParam.second, false));
            else if (addParam.first == "fps")
            {
                fps = parseFpsValue(addParam.second);
            }
            else if (addParam.first == "video-width")
                srtWidth = parsePictureSize("video-width", addParam.second);
            else if (addParam.first == "video-height")
                srtHeight = parsePictureSize("video-height", addParam.second);
            else if (addParam.first == "bottom-offset")
                srtReader->setBottomOffset(strToInt32(addParam.second.c_str()));
            else if (addParam.first == "fadein-time")
                animation.fadeInDuration = parseFadeTime("fadein-time", addParam.second);
            else if (addParam.first == "fadeout-time")
                animation.fadeOutDuration = parseFadeTime("fadeout-time", addParam.second);
            else if (addParam.first == "keep-text")
                srtReader->setKeepText(true);
            // A drawn subtitle is a PG stream of the disc like any other: 3d-plane= was read only on a PGS line, and
            // the subtitles of an SRT line sat at the depth of the screen on a 3D disc, without a word.
            else if (addParam.first == "3d-plane")
                srtReader->setOffsetId(parse3dPlane(addParam.second));
        }
        // save-srt (#643): an SRT copy of the subtitles beside an output that gets them as pictures. Kept as text, the
        // output itself holds the text, and a demux writes the .srt.
        if (const auto saveSrt = addParams.find("save-srt"); saveSrt != addParams.end() && !quiet)
        {
            if (srtReader->keepText())
                LTRACE(LT_WARN, 2, "Warning: save-srt is ignored on a line with keep-text: the subtitles stay text.");
            else if (unquoteStr(saveSrt->second).empty())
                THROW(ERR_USAGE, "save-srt needs the name of the SRT file to write, as save-srt=\"name.srt\"")
            // The file is opened for writing here, before the source is read: naming the source emptied it.
            else if (sameExistingFile(unquoteStr(saveSrt->second), codecStreamName))
                THROW(ERR_USAGE, "save-srt names the subtitle file the track is read from: "
                                     << unquoteStr(saveSrt->second) << ". Give it another name.")
            else
                srtReader->setSaveSrt(unquoteStr(saveSrt->second));
        }
        // The picture size and frame rate are only needed to draw the subtitles. Kept as text they
        // are not drawn, unless the output cannot carry text, and that output says so when it is.
        // The message named "SRT tracks" also for an ASS track and for a demux, and did not say which value was
        // missing or that keep-text needs none of them. A value missing from the line is a fault of the meta file and
        // ends with exit code 1; it ended with 2, the code of a source that cannot be read.
        if (!srtReader->keepText() && (srtWidth == 0 || srtHeight == 0 || fps == 0.0))
        {
            std::vector<const char*> missing;
            if (srtWidth == 0)
                missing.push_back("video-width");
            if (srtHeight == 0)
                missing.push_back("video-height");
            if (fps == 0.0)
                missing.push_back("fps");
            std::string list = missing[0];
            for (size_t i = 1; i < missing.size(); ++i)
                list += (i + 1 == missing.size() ? " and " : ", ") + std::string(missing[i]);
            const auto track = addParams.find("track");
            THROW(ERR_USAGE, "The text subtitles of "
                                 << (track != addParams.end() ? "track " + track->second + " of " : std::string())
                                 << unquoteStr(codecStreamName)
                                 << " are drawn as pictures, which needs the size and frame rate of the video: " << list
                                 << (missing.size() > 1 ? " are" : " is")
                                 << " not given on the line. Give video-width, video-height and fps, or keep-text "
                                    "to keep the subtitles as text (in a Matroska output or a demux).")
        }
        if (srtWidth && srtHeight && fps != 0.0)
        {
            srtReader->setVideoInfo(srtWidth, srtHeight, fps);
            if (!quiet && !srtReader->keepText())
                warnSubtitleCanvas("the text subtitles of " + unquoteStr(codecStreamName), srtWidth, srtHeight, fps);
        }
        srtReader->setFont(font);
        srtReader->setAnimation(animation);
    }
    else
        THROW(ERR_UNKNOWN_CODEC, "Unsupported codec " << codecName)

    if (codecName[0] == 'A')
    {
        auto itr = addParams.find("stretch");
        if (itr != addParams.end())
            dynamic_cast<SimplePacketizerReader*>(rez)->setStretch(parseStretchValue(itr->second));
    }
    // Only an audio track is stretched; on a video or subtitle line the parameter was taken and did nothing
    else if (addParams.find("stretch") != addParams.end() && !quiet)
        LTRACE(LT_WARN, 2,
               "Warning: stretch= applies to audio tracks only, and is ignored on the " << codecName << " track.");
    auto itr = addParams.find("secondary");
    if (itr != addParams.end())
        rez->setIsSecondary(true);

    PIPParams pipParams;
    itr = addParams.find("pipCorner");
    if (itr != addParams.end())
        pipParams.corner = pipCornerFromStr(itr->second);
    itr = addParams.find("pipHOffset");
    if (itr != addParams.end())
        pipParams.hOffset = pipNumber("pipHOffset", itr->second, 4095, "an offset in pixels");
    itr = addParams.find("pipVOffset");
    if (itr != addParams.end())
        pipParams.vOffset = pipNumber("pipVOffset", itr->second, 4095, "an offset in pixels");
    itr = addParams.find("pipLumma");
    if (itr != addParams.end())
        pipParams.lumma = pipNumber("pipLumma", itr->second, 255, "a luma value");
    itr = addParams.find("pipScale");
    if (itr != addParams.end())
        pipParams.scaleIndex = pipScaleFromStr(itr->second);
    rez->setPipParams(pipParams);

    freeOnThrow.given = true;
    return rez;
}

static void cutJoin(MPLSCache& cache, const string& line, const std::vector<string>& names,
                    std::vector<MPLSParser>& result);

std::vector<MPLSParser> METADemuxer::getMplsInfo(const string& mplsFileName, const int angle)
{
    std::vector<MPLSParser> result;

    std::vector<std::string> mplsFiles = splitQuotedStr(mplsFileName.c_str(), '+');
    for (auto& i : mplsFiles)
    {
        // ** ONE ANGLE FOR A PLAYLIST. ** Its tracks come from the clips of the angle, and a track of another angle
        // would play other pictures or sound at the same times: the lines of a playlist take one angle.
        if (const auto chosen = m_playlistAngle.find(i); chosen != m_playlistAngle.end() && chosen->second != angle)
            THROW(ERR_USAGE, "The lines of playlist " << unquoteStr(i) << " ask for angle " << chosen->second
                                                      << " and angle " << angle
                                                      << ": give every line of the playlist the same angle=.")
        auto itr = m_mplsStreamMap.find(i);
        if (itr != m_mplsStreamMap.end())
            result.push_back(itr->second);
        else
        {
            MPLSParser parser;
            if (!parser.parse(unquoteStr(i).c_str()))
            {
                // A playlist that is not there was "Can't parse play list file", as if it were damaged
                const std::string name = unquoteStr(i);
                if (File file; !file.open(name.c_str(), File::ofRead))
                    THROW(ERR_FILE_NOT_FOUND, "Can't open file: " << name << openFailureReason(name))
                THROW(ERR_SOURCE, "Can't parse play list file " << i)
            }
            try
            {
                parser.selectAngle(angle);
            }
            catch (const VodCoreException& e)
            {
                // ** A MISSING ANGLE IS AN ERROR OF THE LINE. ** It was said as one of the source (exit code 2); a
                // title the disc does not have gives 1. The code of the error is now kept.
                THROW(e.m_errCode, e.m_errStr << ": " << unquoteStr(i) << ".")
            }
            if (angle > 1 && parser.isDependStreamExist)
                THROW(ERR_USAGE, "angle=" << angle << " on the 3D playlist " << unquoteStr(i)
                                          << ": the angles of a 3D playlist are not read; its first angle is muxed "
                                             "without angle=.")
            m_playlistAngle[i] = angle;
            if (!m_quiet)
                parser.reportLeftOut(unquoteStr(i), false);
            m_mplsStreamMap[uncutKey(i)] = parser;  // as read, for a join that goes on from it (cutJoin)
            cutPlayItems(parser, unquoteStr(i), m_playlistClipsPlayed);
            m_mplsStreamMap[i] = parser;
            result.push_back(parser);
        }
    }
    if (mplsFiles.size() > 1 && m_playlistClipsPlayed)
        cutJoin(m_mplsStreamMap, mplsFileName, mplsFiles, result);
    return result;
}

// The time of the key picture an entry point names, as its PES header gives it (the entry point map keeps the time
// without its 9 lowest bits), and the times of the first and the last picture shown before it of the pictures that
// follow it in the order of decoding, as an open GOP has them (-1: none). False when the clip file does not have the
// picture where the map says.
static bool keyPictureTimes(const string& m2tsFileName, const int pid, const ClipEntryPoint& key, int64_t& keyPts,
                            int64_t& firstShown, int64_t& lastBefore)
{
    lastBefore = -1;
    File file;
    if (!file.open(m2tsFileName.c_str(), File::ofRead) ||
        file.seek(static_cast<int64_t>(key.spn) * 192, File::SeekMethod::smBegin) == -1)
        return false;
    keyPts = -1;
    std::vector<uint8_t> buffer(192 * 2048);
    // up to the first picture after the key picture that is shown after it, within 64 MiB
    for (int block = 0; block < 170; ++block)
    {
        const int len = file.read(buffer.data(), static_cast<uint32_t>(buffer.size()));
        for (int pos = 0; pos + 192 <= len; pos += 192)
        {
            uint8_t* packet = buffer.data() + pos + 4;  // after the 4 bytes of arrival time
            if (packet[0] != 0x47 || ((packet[1] & 0x1f) << 8 | packet[2]) != pid || !(packet[1] & 0x40) ||
                !(packet[3] & 0x10))
                continue;
            const int offset = packet[3] & 0x20 ? 5 + packet[4] : 4;
            if (offset + 14 > 188)
                continue;
            auto* pes = reinterpret_cast<PESPacket*>(packet + offset);
            if (pes->startCode0 != 0 || pes->startCode1 != 0 || pes->startCode2 != 1 || !(pes->flagsLo & 0x80))
                continue;
            const int64_t pts = pes->getPts();
            if (keyPts < 0)
            {
                if ((pts & ~int64_t{511}) != key.pts)
                    return false;
                keyPts = firstShown = pts;
            }
            else if (pts > keyPts)
                return true;
            else
            {
                firstShown = (std::min)(firstShown, pts);
                lastBefore = (std::max)(lastBefore, pts);
            }
        }
        if (len < static_cast<int>(buffer.size()))
            break;
    }
    return keyPts >= 0;
}

// ** A PLAYLIST THAT PLAYS ONLY A PART OF A CLIP GETS ONLY THAT PART (--playlist-clips=played). ** A play item names a
// clip and the stretch of it that is played, from IN_time to OUT_time. Most play the whole clip, but a playlist may
// play the first seconds of each of many clips, or several stretches of one clip, as a version of a film made of the
// scenes of another. Every clip was muxed whole all the same, from its first picture to its last: the pictures the
// playlist leaves out were in the output, a clip played in several stretches came in whole that many times, and the
// playlist's length, its marks and the places of its play items no longer matched what was muxed.
//
// A clip is now cut where a player starts and stops in it: from the key picture at or before IN_time, where a player
// starts to decode, to the key picture at or after OUT_time, both as the entry point map of the clip information file
// lists them. Only the bytes of the clip around that part are read. The play item's IN_time and OUT_time are moved out
// to those key pictures, so that the length of the playlist, its chapters and the place of each part follow what is
// muxed. Once one play item of a playlist is cut, all of them are read as parts, from their first key picture, so
// that the sound of each part starts where the sound of the part before ends (TSDemuxer::keptInPart).
//
// --playlist-clips=whole keeps the whole clips; the log says when a playlist plays only parts of them. A 3D playlist
// keeps them too: the second view is read from files the map does not count in.
namespace
{
// The key pictures one play item is cut at (cutPlayItems)
struct ItemPlan
{
    int pid = -1;
    std::vector<ClipEntryPoint> keys;
    size_t first = 0;      // the key picture the part starts at
    size_t last = 0;       // the key picture the part ends at; keys.size() at the end of the clip
    bool inFirst = false;  // IN_time is after the first key picture, inside its group of pictures
};

// One playlist of a line, as its clips are cut (cutPlaylists)
struct PlaylistCut
{
    MPLSParser* mpls = nullptr;
    string name;            // the playlist file
    bool cutAlone = false;  // cut by itself, it was cut to the parts it plays (a join may go on from it)
    std::vector<ItemPlan> plans;
    std::vector<string> clips;      // the clip file of each play item, by its full name
    std::vector<uint32_t> inTimes;  // the IN_time of each play item, before a clip muxed whole moves it
    size_t cutItems = 0;
    string what;
    bool cut = false;             // its clips are cut to the parts played
    std::vector<bool> continues;  // a play item goes on from the part before it, in this playlist or the one before
    bool continuedAfter = false;  // its last part goes on in the first part of the next playlist of the line
    bool joinedAfter = false;     // its last part ends where the first part of the next playlist starts
};

// One clip file under two names: the full names of two playlists of one disc, written in other ways
bool sameClipFile(const string& a, const string& b)
{
    if (a == b)
        return true;
    std::error_code ec, ec2;
    const auto normal = [](const string& s, std::error_code& e)
    { return std::filesystem::absolute(pathOfName(s), e).lexically_normal(); };
    const auto pa = normal(a, ec);
    const auto pb = normal(b, ec2);
    if (ec || ec2)
        return false;
    if (pa == pb)
        return true;
    // the same file by another spelling: a link, or on Windows the other case of its letters (not inside a disc image,
    // whose names the file system does not know)
    std::error_code same;
    return std::filesystem::equivalent(pathOfFile(textOfPath(pa)), pathOfFile(textOfPath(pb)), same) && !same;
}

// A play item that goes on in the same clip where the one before it ends, or inside its last group of pictures
bool goesOn(const uint32_t prevIn, const ItemPlan& prev, const string& prevClip, const uint32_t nextIn,
            const ItemPlan& next, const string& nextClip)
{
    // the file names last: comparing them may open both files (sameClipFile), the key pictures are known already
    return !prev.keys.empty() && !next.keys.empty() && next.first >= prev.first && next.first <= prev.last &&
           next.first + 1 >= prev.last && nextIn > prevIn && sameClipFile(nextClip, prevClip);
}

// ** A CLIP MUXED WHOLE IS PLACED AS A WHOLE CLIP. ** The play items kept their IN_time and OUT_time, so the
// chapters, the listing and the place each clip starts at were those of the parts the playlist plays, while the
// output holds the whole clips: a mark 10.4 s into a clip played from there was a chapter at 0, and the marks of
// the next clip came as much early as the parts before them were short of their clips. Each play item now spans
// its clip as the clip information gives it (SequenceInfo), where the play item lies inside that span.
void wholeClipsOf(MPLSParser& mpls, const string& mplsFileName)
{
    const string streamDir = METADemuxer::playlistStreamDir(mplsFileName);
    for (MPLSPlayItem& item : mpls.m_playItems)
    {
        const string clpiName = METADemuxer::findBluRayFile(streamDir, "CLIPINF", item.fileName + ".clpi");
        CLPIParser clpi;
        if (clpiName.empty() || !clpi.parse(clpiName.c_str()) ||
            clpi.presentation_start_time >= clpi.presentation_end_time || item.IN_time < clpi.presentation_start_time ||
            item.OUT_time > clpi.presentation_end_time)
            continue;
        item.IN_time = clpi.presentation_start_time;
        item.OUT_time = clpi.presentation_end_time;
    }
}

// The key pictures of each play item of a playlist; cut is set when its clips are cut to the parts played. quiet: the
// playlist was cut by itself before, and said so.
void planPlaylist(PlaylistCut& c, const bool played, const bool quiet)
{
    MPLSParser& mpls = *c.mpls;
    const string streamDir = METADemuxer::playlistStreamDir(c.name);
    c.plans.assign(mpls.m_playItems.size(), ItemPlan());
    c.clips.clear();
    c.inTimes.clear();
    c.cutItems = 0;
    c.cut = false;
    string unread;
    std::map<string, ItemPlan> maps;  // a clip played in many items is read once
    for (size_t i = 0; i < c.plans.size(); ++i)
    {
        const MPLSPlayItem& item = mpls.m_playItems[i];
        ItemPlan& plan = c.plans[i];
        c.clips.push_back(METADemuxer::mplsTrackToFullName(c.name, item.fileName));
        c.inTimes.push_back(item.IN_time);
        auto known = maps.find(item.fileName);
        if (known == maps.end())
        {
            ItemPlan read;
            const string clpi = METADemuxer::findBluRayFile(streamDir, "CLIPINF", item.fileName + ".clpi");
            if (clpi.empty() || !readClipEntryPoints(clpi, read.pid, read.keys))
                read.keys.clear();
            known = maps.emplace(item.fileName, std::move(read)).first;
        }
        plan.pid = known->second.pid;
        plan.keys = known->second.keys;
        if (plan.keys.empty())
        {
            if (unread.empty())
                unread = item.fileName;
            continue;
        }
        const int64_t in = static_cast<int64_t>(item.IN_time) * 2;
        const int64_t out = static_cast<int64_t>(item.OUT_time) * 2;
        while (plan.first + 1 < plan.keys.size() && plan.keys[plan.first + 1].pts <= in) ++plan.first;
        // a key picture at or after OUT_time: the map keeps its time less up to 511
        plan.last = plan.first + 1;
        while (plan.last < plan.keys.size() && plan.keys[plan.last].pts <= out - 512) ++plan.last;
        // A play item that starts inside the first group of pictures of its clip, as one of a disc tsMuxeR cut with
        // --cut-start does (the clip begins at the key picture before the cut, and the play item at the cut): it was
        // read as the whole clip, so the length and the marks the playlist gives, from IN_time, were not those of what
        // was muxed, from the key picture. It is cut there now, as one that starts in a later group is.
        if (plan.first == 0 && in > plan.keys[0].pts + 511)
        {
            int64_t keyPts = -1, firstShown = -1, lastBefore = -1;
            plan.inFirst =
                keyPictureTimes(c.clips[i], plan.pid, plan.keys[0], keyPts, firstShown, lastBefore) && in > keyPts;
        }
        if (plan.first > 0 || plan.inFirst || plan.last < plan.keys.size())
            ++c.cutItems;
    }
    if (c.cutItems == 0)
        return;
    std::ostringstream what;
    what << extractFileName2(c.name, true) << " plays only a part of its clip in " << c.cutItems << " of its "
         << c.plans.size() << " play items";
    c.what = what.str();
    if (!played)
    {
        if (!quiet)
            LTRACE(LT_INFO, 2,
                   "Playlist " << c.what
                               << ". Each clip is muxed whole (--playlist-clips=whole); --playlist-clips=played muxes "
                                  "only the parts the playlist plays.");
        wholeClipsOf(mpls, c.name);
        return;
    }
    if (mpls.isDependStreamExist)
    {
        if (!quiet)
            LTRACE(LT_WARN, 2,
                   "Warning: playlist " << c.what << ", but it is a 3D playlist, and its clips are muxed whole.");
        wholeClipsOf(mpls, c.name);
        return;
    }
    if (!unread.empty())
    {
        if (!quiet)
            LTRACE(LT_WARN, 2,
                   "Warning: playlist " << c.what << ", but the clip information of clip " << unread
                                        << " gives no map of its key pictures, so the clips are muxed whole.");
        wholeClipsOf(mpls, c.name);
        return;
    }
    c.cut = true;
}

// A play item that goes on in the same clip where the one before it ends, or inside its last group of pictures,
// continues the same stretch of the clip. Each cut at its own key pictures, the group of pictures between them came
// in twice. The first one now ends where the next one starts, and the next one goes on from it with nothing left
// out. One that starts at the same key picture as the one before leaves nothing to that one, and goes on from the
// one before that when that one is continued.
// A play item that starts earlier in the stretch of the one before, or at the same time, plays a part of it again:
// that is no continuation. It was taken for one, as its start lay between the first and the last key picture of
// the one before, which was then cut back to it: a stretch played twice was muxed once, the first play item
// listed with a length of 0, and two play items that overlap gave only the stretch from the start of the first to
// the end of the second. Such a play item is now muxed as a part of its own, as a player plays it.
//
// ** PLAYLISTS OF A JOIN THAT GO ON FROM EACH OTHER IN ONE CLIP ARE MUXED STRAIGHT THROUGH. ** A disc may play one
// clip in several playlists, a part each ("a.mpls"+"b.mpls"+... joins them again). Each playlist was cut by itself,
// from the key picture at or before its start to the one at or after its end, so at every joint the group of
// pictures between the two, with its sound and subtitles, was in the output twice: up to a whole group a joint, one
// second and more. The last play item of a playlist and the first of the next one on the line are now taken as two
// play items of one playlist are, by the same test: the clip goes on straight through the joint. The clip is the
// same by its full name, as two discs both have a clip 00000. A playlist whose clips are muxed whole, or that could
// not be cut by itself, does not go on from its neighbours; a 3D playlist says so. Returns the lines to log.
std::vector<string> continueParts(std::vector<PlaylistCut>& line)
{
    std::vector<string> said;
    for (PlaylistCut& c : line) c.continues.assign(c.plans.size(), false);
    for (size_t k = 0; k < line.size(); ++k)
    {
        PlaylistCut& c = line[k];
        if (c.cut)
            for (size_t i = 0; i + 1 < c.plans.size(); ++i)
                if (goesOn(c.inTimes[i], c.plans[i], c.clips[i], c.inTimes[i + 1], c.plans[i + 1], c.clips[i + 1]))
                {
                    c.plans[i].last = c.plans[i + 1].first;
                    c.continues[i + 1] = c.plans[i + 1].first > c.plans[i].first || c.continues[i];
                }
        if (k + 1 == line.size() || c.plans.empty() || line[k + 1].plans.empty() || c.cutItems == 0 ||
            line[k + 1].cutItems == 0)
            continue;
        PlaylistCut& d = line[k + 1];
        ItemPlan& prev = c.plans.back();
        ItemPlan& next = d.plans.front();
        if (!goesOn(c.inTimes.back(), prev, c.clips.back(), d.inTimes.front(), next, d.clips.front()))
            continue;
        const string clip = d.mpls->m_playItems.front().fileName;
        const string prevName = extractFileName2(c.name, true);
        const string nextName = extractFileName2(d.name, true);
        if (c.cut && d.cut && c.cutAlone && d.cutAlone)
        {
            prev.last = next.first;
            d.continues[0] = next.first > prev.first || c.continues.back();
            c.continuedAfter = d.continues[0];
            c.joinedAfter = true;
            said.push_back("Playlist " + nextName + " goes on in clip " + clip + " from the end of playlist " +
                           prevName +
                           " (inside its last group of pictures): the two are not cut there, and the clip is muxed "
                           "straight through, with nothing in twice.");
        }
        else if (c.mpls->isDependStreamExist || d.mpls->isDependStreamExist)
        {
            const bool both = c.mpls->isDependStreamExist && d.mpls->isDependStreamExist;
            said.push_back("Warning: playlist " + nextName + " goes on in clip " + clip + " from the end of playlist " +
                           prevName + ", but " +
                           (both ? string("both are 3D playlists, whose clips are muxed whole: the output holds "
                                          "that clip once for each of them")
                                 : (c.mpls->isDependStreamExist ? prevName : nextName) +
                                       " is a 3D playlist, whose clips are muxed whole: the part of the clip that "
                                       "the other playlist plays is in the output twice") +
                           ". Mux the clip file itself to have it once.");
        }
    }
    return said;
}

// The part of the clip each play item of a cut playlist muxes. False, with the clip, when a clip does not have a key
// picture where its clip information says; nothing is changed then.
bool cutParts(PlaylistCut& c, string& missing)
{
    MPLSParser& mpls = *c.mpls;
    struct KeyTimes
    {
        bool found = false;
        int64_t pts = -1, firstShown = -1, lastBefore = -1;
    };
    std::map<std::pair<string, size_t>, KeyTimes> keyTimes;  // a key picture where one part ends and the next starts
    const auto timesOf = [&](const string& m2ts, const ItemPlan& plan, const size_t key)
    {
        const auto it = keyTimes.find({m2ts, key});
        if (it != keyTimes.end())
            return it->second;
        KeyTimes t;
        t.found = keyPictureTimes(m2ts, plan.pid, plan.keys[key], t.pts, t.firstShown, t.lastBefore);
        return keyTimes[{m2ts, key}] = t;
    };
    std::vector<MPLSPlayItem> items = mpls.m_playItems;
    for (size_t i = 0; i < items.size(); ++i)
    {
        const ItemPlan& plan = c.plans[i];
        const string& m2ts = c.clips[i];
        ClipPart part;
        part.startCut = plan.first > 0 || plan.inFirst;
        part.continuesPrevious = c.continues[i];
        part.continuedByNext = i + 1 < items.size() ? c.continues[i + 1] : c.continuedAfter;
        int64_t before = -1;
        KeyTimes t = timesOf(m2ts, plan, plan.first);
        bool found = t.found;
        part.startPts = t.pts;
        part.startShown = t.firstShown;
        // read from two key pictures earlier: the sound and subtitles of the first pictures may be stored before them
        if (part.startCut)
            part.firstByte = static_cast<int64_t>(plan.keys[plan.first >= 2 ? plan.first - 2 : 0].spn) * 192;
        if (found && plan.last == plan.first)
        {
            // nothing of its own: the next part starts at the same key picture
            part.endPts = part.startPts;
            part.shownEnd = part.firstShown();
        }
        else if (found && plan.last < plan.keys.size())
        {
            // The pictures of an open GOP shown before the last key picture are made from it and are left out with it,
            // unless the play item shows some of them: then they are kept, with the key picture. A part that the next
            // one continues leaves them to that one.
            t = timesOf(m2ts, plan, plan.last);
            found = t.found;
            part.endPts = t.pts;
            part.shownEnd = t.firstShown;
            before = t.lastBefore;
            if (found && !part.continuedByNext && before >= 0 &&
                static_cast<int64_t>(items[i].OUT_time) * 2 > part.shownEnd)
            {
                part.keepEndKey = true;
                part.shownEnd = part.endPts + (part.endPts - before);
            }
            // and on to 2 s after the last one, for the sound and subtitles stored after it
            size_t after = plan.last;
            while (after < plan.keys.size() && plan.keys[after].pts < plan.keys[plan.last].pts + 2 * 90000) ++after;
            part.endByte = after < plan.keys.size() ? static_cast<int64_t>(plan.keys[after].spn) * 192 : -1;
        }
        if (!found)
        {
            missing = items[i].fileName;
            return false;
        }
        if (part.startCut)
            items[i].IN_time = static_cast<uint32_t>(part.firstShown() / 2);
        if (part.endPts >= 0)
            items[i].OUT_time = (std::max)(items[i].IN_time, static_cast<uint32_t>(part.shownEnd / 2));
        items[i].part = part;
    }
    mpls.m_playItems = items;
    return true;
}

// The playlists of a line, cut together (cutPlayItems). quiet: each was cut by itself before and said what was done
// to it; only the joints are said. False, with the playlist in failed, when a playlist of a join could not be cut:
// nothing is said then, and the caller cuts the line again without the joints of that playlist (cutJoin).
bool cutPlaylists(std::vector<PlaylistCut>& line, const bool played, const bool quiet, size_t* failed = nullptr)
{
    for (PlaylistCut& c : line) planPlaylist(c, played, quiet);
    const std::vector<string> said = continueParts(line);
    for (size_t k = 0; k < line.size(); ++k)
    {
        PlaylistCut& c = line[k];
        if (!c.cut)
            continue;
        string missing;
        if (!cutParts(c, missing))
        {
            // a playlist cut by itself that cannot be cut with its neighbours; one muxed whole by itself stays whole,
            // and the joints of the others are kept
            if (line.size() > 1 && c.cutAlone)
            {
                if (failed)
                    *failed = k;
                return false;
            }
            if (!quiet)
                LTRACE(LT_WARN, 2,
                       "Warning: playlist " << c.what << ", but clip " << missing
                                            << " does not have a key picture where its clip information says, so the "
                                               "clips are muxed whole.");
            wholeClipsOf(*c.mpls, c.name);
            continue;
        }
        if (!quiet)
            LTRACE(LT_INFO, 2,
                   "Playlist " << c.what
                               << ": only the parts played are muxed, each from the key picture at or before where it "
                                  "starts to the key picture at or after where it ends (--playlist-clips=played).");
    }
    for (const string& s : said) LTRACE(s.rfind("Warning", 0) == 0 ? LT_WARN : LT_INFO, 2, s);
    return true;
}
}  // namespace

void METADemuxer::cutPlayItems(MPLSParser& mpls, const string& mplsFileName, const bool played)
{
    std::vector<PlaylistCut> line(1);
    line[0].mpls = &mpls;
    line[0].name = mplsFileName;
    cutPlaylists(line, played, false);
}

// A line that joins playlists ("a.mpls"+"b.mpls"): where one goes on from the one before in the same clip, the
// playlists of the line are cut again, together (continueParts), and kept for the line under joinKey. Each playlist
// stays in the cache as it is cut by itself, for the lines that name it alone. A line whose playlists do not go on
// from each other keeps them as they are; that is noted, so that the next line of the join is not planned again.
static void cutJoin(MPLSCache& cache, const string& line, const std::vector<string>& names,
                    std::vector<MPLSParser>& result)
{
    const string key = joinKey(line);
    if (cache.count(key + "-") > 0)
        return;
    if (cache.count(key + "0") > 0)
    {
        for (size_t k = 0; k < names.size(); ++k) result[k] = cache[key + std::to_string(k)];
        return;
    }
    std::vector<MPLSParser> joined(names.size());
    std::vector<bool> mayJoin(names.size(), false);  // cut by itself to the parts it plays
    for (size_t k = 0; k < names.size(); ++k)
        for (const MPLSPlayItem& item : result[k].m_playItems) mayJoin[k] = mayJoin[k] || item.part.isCut();
    // A playlist that could not be cut together with its neighbours keeps its own cut, and only its joints are left
    // as they were (each try leaves out one more playlist, so it ends)
    bool any = false;
    for (size_t tries = 0; tries <= names.size(); ++tries)
    {
        std::vector<PlaylistCut> cuts(names.size());
        for (size_t k = 0; k < names.size(); ++k)
        {
            joined[k] = cache[uncutKey(names[k])];
            cuts[k].mpls = &joined[k];
            cuts[k].name = unquoteStr(names[k]);
            cuts[k].cutAlone = mayJoin[k];
        }
        size_t failed = names.size();
        if (cutPlaylists(cuts, true, true, &failed))
        {
            for (const PlaylistCut& c : cuts) any = any || c.joinedAfter;
            break;
        }
        if (failed >= names.size() || !mayJoin[failed])
            break;  // (a playlist muxed whole by itself is taken whole above, and does not fail)
        mayJoin[failed] = false;
    }
    if (!any)
    {
        cache[key + "-"] = MPLSParser();
        return;
    }
    for (size_t k = 0; k < names.size(); ++k) result[k] = cache[key + std::to_string(k)] = joined[k];
}

// Where a playlist of the disc plays a TextST clip, for its Stream delay: the lowest playlist that has it
int METADemuxer::textStClipShift(const string& clip)
{
    const string name = extractFileName(clip);
    string dir = extractFileDir(clip);
    dir = dir.substr(0, dir.size() - 1);
    const size_t up = dir.find_last_of("/\\");
    if (up == string::npos)
        return 0;
    std::vector<string> playlists;
    findFiles(dir.substr(0, up + 1) + "PLAYLIST", "*.mpls", &playlists, true);
    std::sort(playlists.begin(), playlists.end());
    for (const string& file : playlists)
    {
        MPLSParser mpls;
        if (!mpls.parse(file.c_str()))
            continue;
        for (size_t i = 0; i < mpls.m_subPaths.size(); ++i)
        {
            int shift = 0;
            if (!mpls.m_subPaths[i].clips.empty() && mpls.m_subPaths[i].clips[0] == name &&
                mpls.subPathShiftMs(static_cast<int>(i), shift))
                return shift;
        }
    }
    return 0;
}

string METADemuxer::findBluRayFile(const string& streamDir, const string& requestDir, const string& requestFile)
{
    string dirName = streamDir.substr(0, streamDir.size() - 1);
    if (strEndWith(strToLowerCase(dirName), "ssif"))
    {
        const size_t pos = dirName.find_last_of("/\\");
        if (pos > 0)
            dirName = streamDir.substr(0, pos);
    }

    // ** IN ANY LETTERS. ** A disc copied with its names in small letters (bdmv/clipinf/00000.clpi) or its files in
    // capitals (00000.CLPI) had no clip information found: a playlist whose play items play parts of their clips was
    // muxed with the whole clips, as successful and without a word, and the languages of the clips were lost.
    const auto onDisc = [](const string& name)
    {
#ifndef _WIN32
        if (!fileExists(name))
            if (const string found = pathAnyCase(name); found != name && fileExists(found))
                return found;
#endif
        return name;
    };
    const size_t tmp = dirName.find_last_of("/\\");
    if (tmp != std::string::npos)
    {
        dirName = streamDir.substr(0, tmp + 1);
        string fileName = onDisc(dirName + requestDir + getDirSeparator() + requestFile);
        if (!fileExists(fileName))
        {
            fileName =
                onDisc(dirName + string("BACKUP") + getDirSeparator() + requestDir + getDirSeparator() + requestFile);
            if (!fileExists(fileName))
                return "";

            return fileName;
        }

        return fileName;
    }

    return "";
}

void METADemuxer::updateReport(const bool checkTime)
{
    const auto currentTime = std::chrono::steady_clock::now();
    if (!checkTime || currentTime - m_lastReportTime > std::chrono::microseconds(250000))
    {
        // The figure is the data read, and it stops at 99.9 percent: the files are still to be closed and the tracks
        // checked after the last byte is read, and that can fail. It said "100.0% complete" over a job that then
        // ended with an error. 100.0 is printed by the job itself, once every final check has passed.
        double progress = 99.9;
        if (m_totalSize > 0)
        {
            const int64_t currentProcessedSize = getDemuxedSize();
            progress = static_cast<double>(currentProcessedSize) / static_cast<double>(m_totalSize) * 100.0;
            if (progress > 99.9)
                progress = 99.9;
            // Never below what was shown already. A converted subtitle track hands on more bytes than it read, which
            // the count makes up with bytes it takes as discarded before the codec has used the ones it was given:
            // the line went below zero, to -145 percent for a DVB track alone. The count itself stays as it is,
            // because the check that a mux read all of its sources compares the same total.
            progress = (std::max)(progress, m_lastProgress);
            m_lastProgress = progress;
        }
        lineBack();
        cout << doubleToStr(progress, 1) << "% complete" << std::endl;
        diagReport::progress(progress);
        m_lastReportTime = currentTime;
    }
}

void METADemuxer::lineBack()
{
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    const HANDLE consoleOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    GetConsoleScreenBufferInfo(consoleOutput, &csbi);
    if (csbi.dwCursorPosition.Y == m_lastProgressY)
    {
        csbi.dwCursorPosition.X = 0;
        m_lastProgressY = csbi.dwCursorPosition.Y;
        csbi.dwCursorPosition.Y--;
        SetConsoleCursorPosition(consoleOutput, csbi.dwCursorPosition);
    }
    else
        m_lastProgressY = csbi.dwCursorPosition.Y + 1;
#else
    // ESC M takes the cursor up a line, over the last progress line. In a file or a pipe it is two bytes in front of
    // the next line, and a script that reads "NN.N% complete" at the start of a line missed every one.
    if (!sLastMsg && isatty(STDOUT_FILENO))
        std::cout << "\x1bM";
    sLastMsg = false;
#endif
}

// ------------------- StreamInfo ---------------------
// A reader that keeps the first blocks of its track back until it can tell the form of the sound in them
// (BurstUnpacker): it has no frame to show yet
static bool awaitsForm(AbstractStreamReader* reader)
{
    if (const auto* ac3 = dynamic_cast<AC3StreamReader*>(reader))
        return ac3->awaitsForm();
    if (const auto* dts = dynamic_cast<DTSStreamReader*>(reader))
        return dts->awaitsForm();
    return false;
}

// The gaps a join puts in the times of the AC-3 track that is merged in, where the units of the TrueHD are placed too
void StreamInfo::giveCoreGaps(TrueHDAC3MergeReader* mergeReader, AbstractReader* ac3Reader) const
{
    auto* trueHd = dynamic_cast<ContainerToReaderWrapper*>(m_dataReader);
    auto* core = dynamic_cast<ContainerToReaderWrapper*>(ac3Reader);
    if (trueHd == nullptr || core == nullptr || !trueHd->placesTrueHd(m_readerID))
        return;
    for (const auto& [atNs, gapNs] : core->takeTimeGaps(m_mergeAc3ReaderId)) mergeReader->addCoreGap(atNs, gapNs);
    for (const AbstractDemuxer::TimeJump& jump : core->takeTimeJumps(m_mergeAc3ReaderId))
        mergeReader->addCoreGap(jump.atNs, jump.gapNs);
}

int StreamInfo::read()
{
    int readRez = 0;
    if (m_asyncMode && !m_notificated && !m_isEOF)
    {
        m_dataReader->notify(m_readerID, m_dataReader->getPreReadThreshold());
        m_notificated = true;
    }

    if (m_lastAVRez != 0)
    {
        if (m_isEOF)
        {
            // A merged TrueHD can reach its own end before its core does: a file of one read block
            // arrives whole, together with its end of data. Its reader then asks for more core, and the
            // core side used to be read only together with more lossless data, which no longer comes.
            // The wait never ended and the lossless audio it held back was dropped at the end, silently.
            // So the core side is read once more, and the reader gets back what it held.
            auto* mergeReader = m_mergeAc3ReaderId >= 0 ? dynamic_cast<TrueHDAC3MergeReader*>(m_streamReader) : nullptr;
            if (mergeReader && !mergeReader->ac3SideEof())
            {
                uint32_t ac3Cnt = 0;
                int ac3Rez = 0;
                AbstractReader* r = m_mergeAc3DataReader ? m_mergeAc3DataReader : m_dataReader;
                uint8_t* ac3Data = r->readBlock(m_mergeAc3ReaderId, ac3Cnt, ac3Rez);
                if (ac3Rez == BufferedFileReader::DATA_NOT_READY || ac3Rez == BufferedFileReader::DATA_DELAYED)
                    return ac3Rez;
                if (ac3Data != nullptr)
                    ac3Data += mergeReader->getTmpBufferSize();
                giveCoreGaps(mergeReader, r);
                mergeReader->setAc3SideData(ac3Data, ac3Cnt);
                // Nothing read and no more promised is the end as well, or this would ask for ever.
                if (ac3Rez == BufferedFileReader::DATA_EOF || ac3Cnt == 0)
                    mergeReader->setAc3SideEof();
                static uint8_t noData[MAX_AV_PACKET_SIZE + 1];
                m_streamReader->setBuffer(noData, 0, true);
                m_lastAVRez = 0;
                return 0;
            }
            m_blockSize = 0;
            return BufferedFileReader::DATA_EOF2;
        }
        m_lastAVRez = 0;

        if (m_mergeAc3ReaderId >= 0)
        {
            auto* mergeReader = dynamic_cast<TrueHDAC3MergeReader*>(m_streamReader);
            if (mergeReader)
            {
                uint32_t ac3Cnt = 0;
                int ac3Rez = 0;
                AbstractReader* r = m_mergeAc3DataReader ? m_mergeAc3DataReader : m_dataReader;
                uint8_t* ac3Data = r->readBlock(m_mergeAc3ReaderId, ac3Cnt, ac3Rez);
                if (ac3Rez == BufferedFileReader::DATA_NOT_READY || ac3Rez == BufferedFileReader::DATA_DELAYED)
                {
                    m_lastAVRez = ac3Rez;
                    return ac3Rez;
                }
                // the reader protocol prefixes every block with a front pad of
                // getTmpBufferSize() bytes (the same value this reader was registered
                // with in createReader); the main path skips it inside setBuffer, and
                // skipping it here too is what makes the side data actual AC-3 instead
                // of pad garbage plus a truncated tail
                if (ac3Data != nullptr)
                    ac3Data += mergeReader->getTmpBufferSize();
                giveCoreGaps(mergeReader, r);
                mergeReader->setAc3SideData(ac3Data, ac3Cnt);
                // The reader must be able to tell "none buffered yet" from "there will never be
                // any more", because a core frame that is due waits for one. With merge-ac3-file
                // the AC-3 can end while most of the lossless track is still to come, so the
                // lossless stream's own end of data is the wrong thing to ask.
                if (ac3Rez == BufferedFileReader::DATA_EOF)
                    mergeReader->setAc3SideEof();
            }
        }

        bool firstBlockOfFile = false;
        m_data = m_dataReader->readBlock(m_readerID, m_blockSize, readRez, &firstBlockOfFile);
        if (readRez == BufferedFileReader::DATA_NOT_READY || readRez == BufferedFileReader::DATA_DELAYED)
        {
            m_lastAVRez = readRez;
            if (readRez == BufferedFileReader::DATA_DELAYED)
                m_waited = true;
            return readRez;
        }
        if (readRez == BufferedFileReader::DATA_EOF)
            m_isEOF = true;
        // A gap in the stream's times, found where the demuxer opened a later file of a join, before the reader
        // gets that file's data
        if (auto* wrapper = dynamic_cast<ContainerToReaderWrapper*>(m_dataReader))
        {
            for (const auto& [atNs, gapNs] : wrapper->takeTimeGaps(m_readerID))
            {
                m_streamReader->addTimeGap(atNs, gapNs);
                m_joinGaps.push_back(llround(static_cast<double>(gapNs) * INTERNAL_PTS_FREQ / 1e9));
            }
            for (const AbstractDemuxer::TimeJump& jump : wrapper->takeTimeJumps(m_readerID))
            {
                m_streamReader->addTimeJump(jump.atByte, jump.toNs, jump.atNs, jump.gapNs);
                // a PES mark is no gap: where it moves the clock, the reader says so (takeMarkGap)
                if (jump.gapNs != AbstractDemuxer::PES_MARK && jump.gapNs != AbstractDemuxer::HOLE_MARK)
                    m_joinGaps.push_back(llround(static_cast<double>(jump.gapNs) * INTERNAL_PTS_FREQ / 1e9));
            }
            m_streamReader->addDamagedBytes(wrapper->takeDamagedBytes(m_readerID));
            for (const AbstractDemuxer::FramePlace& place : wrapper->takeFramePlaces(m_readerID))
            {
                m_streamReader->addFramePlace(place);
                if (place.waitNs > 0)
                    m_joinGaps.push_back(llround(static_cast<double>(place.waitNs) * INTERNAL_PTS_FREQ / 1e9));
            }
            // where a later file of a join of transport streams or Matroska files begins in the track's data, as
            // onJoinedFileStart says it for a join of elementary streams
            for (const int64_t atByte : wrapper->takeJoinStarts(m_readerID)) m_streamReader->addJoinStart(atByte);
            if (auto* srt = dynamic_cast<SRTStreamReader*>(m_streamReader))
            {
                for (const int64_t ms : wrapper->takeTouchingCues(m_readerID)) srt->addTouchingCue(ms);
                for (const auto& [ms, nextMs] : wrapper->takeNextCueStarts(m_readerID))
                    srt->addNextCueStart(ms, nextMs);
                for (const int64_t ms : wrapper->takeJoints(m_readerID)) srt->addJoint(ms);
            }
        }
        // The file reader begins each later file of a join ("a.264"+"b.264") with a block of its own
        if (firstBlockOfFile && m_readCnt > 0 && m_blockSize > 0)
            m_streamReader->onJoinedFileStart();
        if (m_waited && m_blockSize > 0)
        {
            m_waited = false;
            m_streamReader->afterWait();
        }
        m_streamReader->setBuffer(m_data, m_blockSize, m_isEOF);
        m_readCnt += m_blockSize;
        m_notificated = false;
        // A stream that begins in a later clip of a join, such as the film's audio after a logo clip without any,
        // is moved to where that clip begins, as a timeshift= would move it. Its reader counts time from its own
        // first frame and cannot know this, so the audio used to start with the logo. The demuxer has seen the
        // stream's first PES by the time its first data arrives here, and for every stream of the first clip the
        // start is 0, which changes nothing.
        if (!m_clipStartTaken && m_readCnt > 0)
        {
            m_clipStartTaken = true;
            if (auto* wrapper = dynamic_cast<ContainerToReaderWrapper*>(m_dataReader))
            {
                const int64_t start = ptsToInternalClock(wrapper->getTrackClipStart(m_readerID));
                if (start > 0)
                {
                    m_timeShift += start;
                    m_lastDTS = largerOf(m_lastDTS, m_timeShift);
                }
            }
        }
        // ** A TRACK IS ASKED WHAT IT IS ONCE ITS READER HAS FRAMES. ** The mux reads one block of each track and then
        // asks its reader for the kind of the stream. A reader of sound packed in samples keeps the first blocks back
        // until it can tell their form: a WAV whose data begin behind a large chunk, or a track whose first bursts
        // lie behind its first block. It had nothing to show then, and E-AC-3 so packed was declared as AC-3 in a
        // transport stream (stream type 0x81) and demuxed under the name .ac3, AC-3 without its descriptor. The
        // track is read on at once until its reader has told.
        if (!m_isEOF && m_blockSize > 0 && awaitsForm(m_streamReader))
        {
            m_lastAVRez = AbstractStreamReader::NEED_MORE_DATA;
            return read();
        }
    }
    return readRez;
}

// ------------------------------ ContainerToReaderWrapper --------------------------------

void ContainerToReaderWrapper::prepareBuffers(DemuxerData& demuxerData) const
{
    if (!demuxerData.m_firstRead)
        return;
    for (const auto& [pid, policy] : demuxerData.m_pids)
    {
        MemoryBlock& vect = demuxerData.demuxedData[pid];
        vect.reserve(static_cast<int>(demuxerData.m_demuxer->getFileBlockSize() + m_readBuffOffset));
        vect.resize(static_cast<int>(m_readBuffOffset));
    }
    demuxerData.m_firstRead = false;
}

void ContainerToReaderWrapper::setMoved(const uint32_t readerID, const bool picture, const int64_t ns,
                                        const bool fromStart)
{
    const auto reader = m_readerInfo.find(readerID);
    if (reader == m_readerInfo.end())
        return;
    DemuxerData& data = reader->second.m_demuxerData;
    if (picture)
        data.m_pictureMoved = ns;
    else
        data.m_moved[reader->second.m_pid] = {ns, fromStart};
}

// Whether the sound of a file pauses at a hole of the picture of another one. The hole is looked for where the output
// has it: the sound of a recording that begins later than its picture is put right with timeshift=, and was asked that
// much off the pause they share.
SoundTimes::Answer ContainerToReaderWrapper::askSound(const DemuxerData& data, const AbstractDemuxer::HoleAsked& hole,
                                                      const int64_t pictureMoved, const bool noMore)
{
    std::map<int64_t, PIDSet> tracks;  // by how far they are moved against the picture
    for (const int pid : data.m_sounds)
    {
        const auto moved = data.m_moved.find(pid);
        const int64_t by = moved == data.m_moved.end()
                               ? 0
                               : moved->second.ns - (moved->second.fromStart ? data.m_demuxer->soundLeadNs(pid) : 0);
        tracks[by - pictureMoved].insert(pid);
    }
    auto result = SoundTimes::Answer::None;
    bool unknown = false;
    for (const auto& [by, taken] : tracks)
    {
        AbstractDemuxer::HoleAsked at = hole;
        at.from -= by;
        at.to -= by;
        if (by != 0 && at.parts > 1)
            at.parts = 0;  // it can lie in another file of a join: by the time
        auto answer = data.m_demuxer->soundAround(at, taken, noMore);
        // Two joins of as many files are compared file by file. They can be cut at different places all the same: where
        // the sound of that file does not pause, a pause at that time of the whole join counts too.
        if (at.parts > 1 && at.start != INT64_MIN &&
            (answer == SoundTimes::Answer::RunsOn || answer == SoundTimes::Answer::None))
        {
            at.parts = 0;
            const auto byTime = data.m_demuxer->soundAround(at, taken, noMore);
            if (byTime == SoundTimes::Answer::Paused || (byTime == SoundTimes::Answer::Unknown && !noMore))
                answer = byTime;
        }
        if (answer == SoundTimes::Answer::RunsOn)
            return answer;
        unknown = unknown || answer == SoundTimes::Answer::Unknown;
        if (answer == SoundTimes::Answer::Paused ||
            (answer == SoundTimes::Answer::Silent && result == SoundTimes::Answer::None))
            result = answer;
    }
    return unknown && !(noMore && result == SoundTimes::Answer::Paused) ? SoundTimes::Answer::Unknown : result;
}

// Before a mux reads its tracks: each file with a picture is told of the sound of others that is muxed with it, timed
// or raw, and where its rate is the picture's, the rate it gives then is taken
void METADemuxer::settleRates()
{
    const bool rawSound =
        std::any_of(m_codecInfo.begin(), m_codecInfo.end(), [this](const StreamInfo& si)
                    { return !si.m_codec.empty() && si.m_codec[0] == 'A' && si.m_dataReader != &m_containerReader; });
    for (auto& [name, data] : m_containerReader.m_demuxers)
    {
        AbstractDemuxer* demuxer = data.m_demuxer;
        const auto& files = m_containerReader.m_demuxers;
        if (demuxer == nullptr || (!rawSound && std::none_of(files.begin(), files.end(),
                                                             [&](const auto& other)
                                                             {
                                                                 const AbstractDemuxer* sound = other.second.m_demuxer;
                                                                 return sound != nullptr && sound != demuxer &&
                                                                        !other.second.m_sounds.empty() &&
                                                                        sound->tellsSound();
                                                             })))
            continue;
        if (!demuxer->soundElsewhereMuxed(data.m_pidSet))
            continue;
        for (const StreamInfo& si : m_codecInfo)
        {
            auto* video = dynamic_cast<MPEGStreamReader*>(si.m_streamReader);
            if (video == nullptr || !video->rateFromContainer() || si.m_dataReader != &m_containerReader ||
                si.m_streamName != name)
                continue;
            if (const double fps = correctFps(demuxer->getTrackFps(si.m_pid)); fps > 0.0)
                video->setContainerFPS(fps);
        }
    }
}

// ** SOUND WITHOUT TIMES TELLS NO PAUSE. ** A hole of the picture was kept where no track with times plays, as beside
// an .ac3 file. Such a file made from a recording that paused has lost the pause: the picture came late by each hole.
// It is closed, as tsMuxeR 4.0.0 closed it, and said once for each file with a picture.
SoundTimes::Answer ContainerToReaderWrapper::soundElsewhere(const AbstractDemuxer* asking,
                                                            const AbstractDemuxer::HoleAsked& hole)
{
    auto result = SoundTimes::Answer::None;
    bool told = true;
    const bool first = m_beingRead.insert(asking).second;
    int64_t pictureMoved = 0;
    for (const auto& [name, data] : m_demuxers)
        if (data.m_demuxer == asking)
            pictureMoved = data.m_pictureMoved;
    for (auto& [name, data] : m_demuxers)
    {
        AbstractDemuxer* demuxer = data.m_demuxer;
        if (demuxer == nullptr || demuxer == asking || data.m_sounds.empty())
            continue;
        // what is read is kept for the tracks of the file, up to a quarter of the buffer limit
        const auto room = [&held = data.demuxedData]()
        {
            return std::all_of(held.begin(), held.end(),
                               [](const auto& track) { return track.second.size() <= MAX_DEMUX_BUFFER_SIZE / 4; });
        };
        bool ended = false;
        auto answer = askSound(data, hole, pictureMoved, false);
        // (a file that is being read for another one is asked for what is read of it)
        if (answer == SoundTimes::Answer::Unknown && m_beingRead.insert(demuxer).second)
        {
            while (answer == SoundTimes::Answer::Unknown && !ended && !m_terminated && room())
            {
                prepareBuffers(data);
                int64_t discarded = 0;
                ended = demuxer->simpleDemuxBlock(data.demuxedData, data.m_pidSet, discarded) != 0;
                m_discardedSize += discarded;
                answer = askSound(data, hole, pictureMoved, false);
            }
            m_beingRead.erase(demuxer);
        }
        if (answer == SoundTimes::Answer::Unknown)
            answer = askSound(data, hole, pictureMoved, true);
        if (answer == SoundTimes::Answer::Unknown)
            answer = ended ? SoundTimes::Answer::None : SoundTimes::Answer::RunsOn;
        told = told && demuxer->tellsSound();
        if (answer != SoundTimes::Answer::None &&
            (answer != SoundTimes::Answer::Silent || result == SoundTimes::Answer::None))
            result = answer;
        if (answer == SoundTimes::Answer::RunsOn)
            break;
    }
    if (first)
        m_beingRead.erase(asking);
    const bool untimed = m_untimedSound && !hole.ownSound && !m_owner.demuxOutput();  // (a demux puts out no times)
    if (result != SoundTimes::Answer::None || (!untimed && (told || hole.left)))
        return result;
    // (one after the --cut-end, which counts without the gaps closed before, is not in the output)
    const auto inOutput = [&]
    {
        if (m_owner.cutEnd() <= 0 || hole.start == INT64_MIN)
            return true;
        const int64_t from = hole.start + hole.from;
        int64_t closed = 0;
        for (const auto& [begin, length] : m_closedUntimed[asking])
            if (begin < from)
                closed += length;
        return static_cast<double>(from + pictureMoved - closed) * INTERNAL_PTS_FREQ / 1e9 <
               static_cast<double>(m_owner.cutEnd());
    };
    const bool said = m_owner.demuxOutput() || !inOutput() || !m_holeSaid.insert(asking).second;
    if (untimed && hole.start != INT64_MIN)
        m_closedUntimed[asking][hole.start + hole.from] = hole.length;
    if (!said)
        for (const auto& [name, data] : m_demuxers)
            if (data.m_demuxer == asking)
            {
                const std::string at = hole.start != INT64_MIN
                                           ? " at " + floatToTime(static_cast<double>(hole.start + hole.from) / 1e9)
                                           : "";
                if (untimed)
                {
                    data.m_demuxer->closingSaid();
                    LTRACE(LT_WARN, 2,
                           "Warning: " << unquoteStr(name) << ": a gap in the picture" << at
                                       << " was closed, because the sound comes from a file without times. Picture and "
                                          "sound may be out of step after the gap.");
                }
                else
                    LTRACE(LT_WARN, 2,
                           "Warning: " << unquoteStr(name)
                                       << ": the sound after a gap in the picture could not be checked, so picture and "
                                          "sound may be out of step after the gap"
                                       << at << ".");
            }
    return untimed ? SoundTimes::Answer::Paused : result;
}

uint8_t* ContainerToReaderWrapper::readBlock(const int readerID, uint32_t& readCnt, int& rez, bool* firstBlockVar)
{
    rez = 0;
    uint8_t* data = nullptr;
    const auto itr = m_readerInfo.find(readerID);
    if (itr == m_readerInfo.end())
        return nullptr;

    DemuxerData& demuxerData = itr->second.m_demuxerData;
    const int pid = itr->second.m_pid;
    const uint32_t nFileBlockSize = demuxerData.m_demuxer->getFileBlockSize();

    prepareBuffers(demuxerData);
    StreamData& streamData = demuxerData.demuxedData[pid];

    const uint32_t lastReadCnt = demuxerData.lastReadCnt[pid];
    if (lastReadCnt > 0)
    {
        demuxerData.lastReadCnt[pid] = 0;
        const size_t currentSize = streamData.size() - m_readBuffOffset;
        assert(currentSize >= lastReadCnt);
        if (currentSize > lastReadCnt)
        {
            uint8_t* dataStart = streamData.data() + m_readBuffOffset;
            memmove(dataStart, dataStart + lastReadCnt, static_cast<size_t>(currentSize) - lastReadCnt);
        }
        streamData.resize(static_cast<int>(m_readBuffOffset + currentSize - lastReadCnt));
        demuxerData.lastReadCnt[pid] = 0;
    }

    readCnt = static_cast<uint32_t>((smallerOf(streamData.size(), nFileBlockSize) - m_readBuffOffset));
    const DemuxerReadPolicy policy = demuxerData.m_pids[pid];
    // ** A SUBTITLE DUE BEFORE ITS PLACE IN THE FILE IS READ AHEAD FOR. ** The packets of a sparse track are taken
    // as the file is read for the other tracks, so with a negative timeshift each came as late as the shift: every
    // PGS of a Matroska file with timeshift=-3000ms reached the output 1.7 to 2.5 s after it was due, and of a disc
    // clip the same. While such a track has nothing buffered, the file is read on to the time its next packet can
    // be due at (setReadAhead), where the demuxer says how far it has read (Matroska, transport stream), as long as
    // no track of the file holds a quarter of the buffer limit.
    const int64_t aheadTo = itr->second.m_readAheadTo;
    const auto readAhead = [&]()
    {
        if (aheadTo == INT64_MIN || policy != DemuxerReadPolicy::drpFragmented)
            return false;
        const int64_t at = demuxerData.m_demuxer->getDemuxedTime();
        if (at < 0 || at >= aheadTo)
            return false;
        for (const auto& [otherPid, otherData] : demuxerData.demuxedData)
            if (otherData.size() > MAX_DEMUX_BUFFER_SIZE / 4)
                return false;
        return true;
    };
    // ** A TRACK THAT STARTS LATE DOES NOT HOLD UP THE OTHERS. ** A track of a file whose first data comes after more
    // than MAX_DEMUX_BUFFER_SIZE of the other tracks, as a commentary that begins 5 minutes into a film of 10 Mbit/s,
    // read the file on alone for its first block, and the job ended with "Reading buffer overflow". While such a track
    // has never had data, it waits (DATA_DELAYED) once another track of the file holds a quarter of that limit, and
    // the others are muxed on; it is read again as soon as the file has given it data.
    //
    // ** AND A TRACK THAT STOPS FOR A WHILE DOES NOT EITHER. ** A track that has had data and then has no packet for
    // as long, as a commentary or a second language that drops out for a minute of a recording, read the file on in
    // the same way to fill its next block, and the job ended with the same error. It waits in the same way when it
    // has nothing left while another track holds a quarter of the limit, and what it has left, less than a block,
    // is handed on first. Only for a file whose demuxer says how far it has read (transport stream, Matroska): an
    // MP4 file stores its tracks in chunks of its own and is read on as before.
    const bool waitsForStart = !itr->second.m_gotData && policy == DemuxerReadPolicy::drpReadSequence;
    const bool waitsInGap = itr->second.m_gotData && policy == DemuxerReadPolicy::drpReadSequence &&
                            demuxerData.m_demuxer->getDemuxedTime() >= 0;
    const auto othersHeld = [&]()
    {
        for (const auto& [otherPid, otherData] : demuxerData.demuxedData)
            if (otherPid != pid && otherData.size() > MAX_DEMUX_BUFFER_SIZE / 4)
                return true;
        return false;
    };
    // ** THE MARKS OF A HOLE COME BEFORE ITS PICTURES DO. ** A hole in the source's picture times is found some
    // pictures after its first one (AbstractDemuxer::heldTail). At a high rate a block of the video held that picture
    // and the reader read it before its marks came: up to 8 pictures after the hole kept the count, early against the
    // sound by the whole hole. The data whose marks may still come is held back, but at the end of the file, or where
    // another track of the file holds a quarter of the buffer limit (it waits as it would for any data). A track that
    // waited (DATA_DELAYED) reads on while it has data, held back or not: where all it had was held, it waited on, and
    // the other tracks were muxed before it, so that a file without a hole was put out in another order than before.
    uint32_t buffered = 0;  // what handOut would give without holding back
    const auto handOut = [&]()
    {
        const auto count = static_cast<uint32_t>((smallerOf(streamData.size(), nFileBlockSize) - m_readBuffOffset));
        buffered = count;
        const int64_t tail = demuxerData.m_demuxer->heldTail(pid);
        if (tail <= 0 || count == 0 || demuxerData.m_demuxer->getLastReadRez() == DATA_EOF || othersHeld())
            return count;
        const int64_t free = static_cast<int64_t>(streamData.size()) - m_readBuffOffset - tail;
        // the reader of the picture learns the depth of the pictures' order from the first block: it is not cut short
        // at a hole near the start whose sound is still to be read
        if (!itr->second.m_gotData && free < count && demuxerData.m_demuxer->holeWaits(pid))
            return uint32_t{0};
        return static_cast<uint32_t>(std::clamp(free, int64_t{0}, static_cast<int64_t>(count)));
    };
    readCnt = handOut();
    // A short rest is handed on as it is once the demuxer has reached the end: reading on cannot add to it. The test
    // read lastReadCnt, a byte count that is always 0 here (taken above), twice against DATA_EOF2, so it never held.
    if ((readCnt > 0 && (policy == DemuxerReadPolicy::drpFragmented || demuxerData.lastReadRez[pid] == DATA_EOF ||
                         demuxerData.lastReadRez[pid] == DATA_EOF2)) ||
        readCnt >= MIN_READED_BLOCK)
    {
        data = streamData.data();
        demuxerData.lastReadCnt[pid] = readCnt;
        demuxerData.lastReadRez[pid] = 0;
        itr->second.m_gotData = true;
    }
    else if (demuxerData.lastReadRez[pid] != DATA_DELAYED || demuxerData.m_allFragmented || readAhead() ||
             ((waitsForStart || waitsInGap) && buffered > 0))
    {
        int demuxRez;
        // what the file has given since this track asked, for the message below
        int64_t heldAtStart = 0;
        for (const auto& [anyPid, anyData] : demuxerData.demuxedData) heldAtStart += anyData.size();
        do
        {
            int64_t discardSize = 0;
            demuxRez =
                demuxerData.m_demuxer->simpleDemuxBlock(demuxerData.demuxedData, demuxerData.m_pidSet, discardSize);
            for (auto itr1 = demuxerData.demuxedData.begin(); itr1 != demuxerData.demuxedData.end() && !m_terminated;
                 ++itr1)
            {
                if (itr1->second.size() > MAX_DEMUX_BUFFER_SIZE)
                {
                    string ext = strToUpperCase(extractFileExt(demuxerData.m_streamName));
                    // ** SAY WHICH TRACK IS WAITED FOR. ** The message sent the user to fps= also where one track
                    // has no packets for a long stretch of the file, a track that starts late or stops for a while,
                    // and the file was read on for it until another track overflowed: no fps= helps there.
                    int64_t heldNow = 0;
                    for (const auto& [anyPid, anyData] : demuxerData.demuxedData) heldNow += anyData.size();
                    const bool waitedFor = itr1->first != pid && readCnt < MIN_READED_BLOCK &&
                                           heldNow - heldAtStart > MAX_DEMUX_BUFFER_SIZE / 4;
                    if (ext != "MOV" && ext != "MP4" && ext != "M4V" && ext != "M4A" && waitedFor)
                        THROW(
                            ERR_CONTAINER_STREAM_NOT_SYNC,
                            "Reading buffer overflow: track "
                                << pid << " of " << demuxerData.m_streamName << " has no data in "
                                << (heldNow - heldAtStart) / (1024 * 1024)
                                << " MiB of the file, as a track that starts late or stops for a while, and more "
                                   "than "
                                << MAX_DEMUX_BUFFER_SIZE / (1024 * 1024)
                                << " MiB of another track of it wait to be muxed. tsMuxeR waits for such a track in a "
                                   "transport stream or a Matroska file only: remux the file into one of them, or "
                                   "mux the track from a file of its own.")
                    if (ext != "MOV" && ext != "MP4" && ext != "M4V" && ext != "M4A")
                        THROW(ERR_CONTAINER_STREAM_NOT_SYNC,
                              "Reading buffer overflow: more than "
                                  << MAX_DEMUX_BUFFER_SIZE / (1024 * 1024) << " MiB of one track of "
                                  << demuxerData.m_streamName
                                  << " wait to be muxed. Either a picture of it is larger than 256 MiB, which tsMuxeR "
                                     "cannot read, or the tracks of the file are far out of step: check the fps= of "
                                     "its tracks.")
                }
            }
            m_discardedSize += discardSize;
            readCnt = handOut();
        } while (demuxRez == 0 && !m_terminated &&
                 ((readCnt < MIN_READED_BLOCK && policy != DemuxerReadPolicy::drpFragmented &&
                   !(waitsForStart && readCnt == 0 && othersHeld()) && !(waitsInGap && othersHeld())) ||
                  (readCnt == 0 && readAhead())));

        demuxerData.lastReadCnt[pid] = readCnt;
        data = streamData.data();
        if (readCnt > 0)
        {
            itr->second.m_gotData = true;
            rez = demuxerData.m_demuxer->getLastReadRez();
            // ** THE END COMES WITH THE LAST BLOCK, NOT WITH ONE BEFORE IT. ** The demuxer can reach the end of its
            // file with more than a block of this track still held. The first block was handed on as the end, the
            // reader took no more, and the rest of the track was lost. An AC-3 track alone in a Matroska file lost up
            // to 30 KB at its end, without a word, when the last read of the file came just under a block. An ASS
            // track drawn with libass gives the pictures of its last event at the end of its file, 2.4 MB in one
            // packet for a fade with a move: the last animation was missing and the job ended with "The mux stopped
            // before the source was finished".
            if (rez == DATA_EOF && streamData.size() > nFileBlockSize)
                rez = 0;
        }
        else if (demuxerData.m_demuxer->getLastReadRez() == DATA_EOF)
            rez = DATA_EOF;
        else
        {
            if (policy == DemuxerReadPolicy::drpReadSequence && !((waitsForStart || waitsInGap) && demuxRez == 0))
                rez = DATA_NOT_READY;
            else
                rez = DATA_DELAYED;
        }
        demuxerData.lastReadRez[pid] = rez;
    }
    else
        rez = DATA_DELAYED;
    return data;
}

void ContainerToReaderWrapper::terminate()
{
    m_terminated = true;
    for (const auto& demuxer : m_demuxers) demuxer.second.m_demuxer->terminate();
}

const uint8_t* ContainerToReaderWrapper::getTrackCodecPrivate(const uint32_t readerID, int& size)
{
    const auto it = m_readerInfo.find(readerID);
    if (it == m_readerInfo.end())
    {
        size = 0;
        return nullptr;
    }
    const ReaderInfo& ri = it->second;
    return ri.m_demuxerData.m_demuxer->getTrackCodecPrivate(ri.m_pid, size);
}

void ContainerToReaderWrapper::setReadAhead(const uint32_t readerID, const int64_t until)
{
    const auto it = m_readerInfo.find(readerID);
    if (it != m_readerInfo.end())
        it->second.m_readAheadTo = until;
}

std::vector<int64_t> ContainerToReaderWrapper::takeTouchingCues(const uint32_t readerID)
{
    const auto it = m_readerInfo.find(readerID);
    if (it == m_readerInfo.end())
        return {};
    const ReaderInfo& ri = it->second;
    return ri.m_demuxerData.m_demuxer->takeTouchingCues(ri.m_pid);
}

std::vector<std::pair<int64_t, int64_t>> ContainerToReaderWrapper::takeNextCueStarts(const uint32_t readerID)
{
    const auto it = m_readerInfo.find(readerID);
    if (it == m_readerInfo.end())
        return {};
    const ReaderInfo& ri = it->second;
    return ri.m_demuxerData.m_demuxer->takeNextCueStarts(ri.m_pid);
}

std::vector<int64_t> ContainerToReaderWrapper::takeJoints(const uint32_t readerID)
{
    const auto it = m_readerInfo.find(readerID);
    if (it == m_readerInfo.end())
        return {};
    const ReaderInfo& ri = it->second;
    auto* mov = dynamic_cast<MovDemuxer*>(ri.m_demuxerData.m_demuxer);
    return mov ? mov->takeJoints(ri.m_pid) : std::vector<int64_t>{};
}

std::vector<int64_t> ContainerToReaderWrapper::takeJoinStarts(const uint32_t readerID)
{
    const auto it = m_readerInfo.find(readerID);
    if (it == m_readerInfo.end())
        return {};
    const ReaderInfo& ri = it->second;
    return ri.m_demuxerData.m_demuxer->takeJoinStarts(ri.m_pid);
}

std::vector<AbstractDemuxer::TimeJump> ContainerToReaderWrapper::takeTimeJumps(const uint32_t readerID)
{
    const auto it = m_readerInfo.find(readerID);
    if (it == m_readerInfo.end())
        return {};
    const ReaderInfo& ri = it->second;
    return ri.m_demuxerData.m_demuxer->takeTimeJumps(ri.m_pid);
}

bool ContainerToReaderWrapper::placesTrueHd(const uint32_t readerID) const
{
    const auto it = m_readerInfo.find(readerID);
    return it != m_readerInfo.end() && it->second.m_demuxerData.m_demuxer->placesTrueHd();
}

int64_t ContainerToReaderWrapper::takeDamagedBytes(const uint32_t readerID)
{
    const auto it = m_readerInfo.find(readerID);
    return it == m_readerInfo.end() ? 0 : it->second.m_demuxerData.m_demuxer->takeDamagedBytes(it->second.m_pid);
}

std::vector<AbstractDemuxer::FramePlace> ContainerToReaderWrapper::takeFramePlaces(const uint32_t readerID)
{
    const auto it = m_readerInfo.find(readerID);
    if (it == m_readerInfo.end())
        return {};
    const ReaderInfo& ri = it->second;
    return ri.m_demuxerData.m_demuxer->takeFramePlaces(ri.m_pid);
}

std::vector<std::pair<int64_t, int64_t>> ContainerToReaderWrapper::takeTimeGaps(const uint32_t readerID)
{
    const auto it = m_readerInfo.find(readerID);
    if (it == m_readerInfo.end())
        return {};
    const ReaderInfo& ri = it->second;
    return ri.m_demuxerData.m_demuxer->takeTimeGaps(ri.m_pid);
}

int64_t ContainerToReaderWrapper::getTrackClipStart(const uint32_t readerID)
{
    const auto it = m_readerInfo.find(readerID);
    if (it == m_readerInfo.end())
        return 0;
    const ReaderInfo& ri = it->second;
    return ri.m_demuxerData.m_demuxer->getTrackClipStart(ri.m_pid);
}

void ContainerToReaderWrapper::resetDelayedMark() const
{
    for (auto& itr : m_readerInfo)
    {
        DemuxerData& demuxerData = itr.second.m_demuxerData;
        for (auto& itr2 : demuxerData.lastReadRez)
        {
            if (itr2.second == DATA_DELAYED)
                itr2.second = 0;
        }
    }
}

int ContainerToReaderWrapper::createReader(const int readBuffOffset)
{
    m_readBuffOffset = readBuffOffset;
    return ++m_readerCnt;
}

void ContainerToReaderWrapper::deleteReader(const int readerID)
{
    const auto itr = m_readerInfo.find(readerID);
    if (itr == m_readerInfo.end())
        return;
    const ReaderInfo& ri = itr->second;
    ri.m_demuxerData.m_pids.erase(ri.m_pid);
    if (ri.m_demuxerData.m_pids.empty())
    {
        delete ri.m_demuxerData.m_demuxer;
        m_demuxers.erase(ri.m_demuxerData.m_streamName);
    }
    m_readerInfo.erase(itr);
}

bool ContainerToReaderWrapper::openStream(int readerID, const char* streamName, int pid, const CodecInfo* codecInfo)
{
    AbstractDemuxer* demuxer = m_demuxers[streamName].m_demuxer;
    if (demuxer == nullptr)
    {
        string ext = strToUpperCase(extractFileExt(streamName));
        if ((ext == "264" || ext == "H264" || ext == "MVC") && pid)
        {
            demuxer = m_demuxers[streamName].m_demuxer = new CombinedH264Demuxer(m_readManager, "");
            m_demuxers[streamName].m_streamName = streamName;
        }
        else if (ext == "TS" || ext == "M2TS" || ext == "MTS" || ext == "M2T" || ext == "SSIF")
        {
            demuxer = m_demuxers[streamName].m_demuxer = new TSDemuxer(m_readManager, "");
            static_cast<TSDemuxer*>(demuxer)->allowSecondLook();
            m_demuxers[streamName].m_streamName = streamName;
        }
        else if (ext == "EVO" || ext == "VOB" || ext == "MPG" || ext == "MPEG" || isVobSubPair(unquoteStr(streamName)))
        {
            demuxer = m_demuxers[streamName].m_demuxer = new ProgramStreamDemuxer(m_readManager);
            m_demuxers[streamName].m_streamName = streamName;
        }
        else if (ext == "MKV" || ext == "MKA" || ext == "MKS" || ext == "MK3D" || ext == "WEBM" ||
                 isMemorySourceExt(ext))
        {
            demuxer = m_demuxers[streamName].m_demuxer = new MatroskaDemuxer(m_readManager);
            static_cast<MatroskaDemuxer*>(demuxer)->allowSecondLook();
            m_demuxers[streamName].m_streamName = streamName;
        }
        else if (ext == "MOV" || ext == "MP4" || ext == "M4V" || ext == "M4A")
        {
            demuxer = m_demuxers[streamName].m_demuxer = new MovDemuxer(m_readManager);
            m_demuxers[streamName].m_streamName = streamName;
        }
        else
            THROW(ERR_UNSUPPORTER_CONTAINER_FORMAT, "Unsupported container format: " << streamName)
        if (m_rawSound)
            demuxer->setRawSound();
        if (m_owner.matroskaOutput())
            demuxer->setLongestStep(10 * 90000);
        demuxer->setFileIterator(m_demuxers[streamName].m_iterator);
        demuxer->setOtherSound([this, demuxer](const AbstractDemuxer::HoleAsked& hole)
                               { return soundElsewhere(demuxer, hole); });

        // a file the demuxer cannot open (still encrypted, damaged) ends the job: the demuxer is not left behind
        try
        {
            demuxer->openFile(streamName);
        }
        catch (...)
        {
            delete demuxer;
            m_demuxers[streamName].m_demuxer = nullptr;
            throw;
        }
    }

    // the times the frame rate is judged by (MuxerManager::warnFrameRate, and a scan)
    if (codecInfo != nullptr && !codecInfo->programName.empty() && codecInfo->programName[0] == 'V')
        demuxer->keepSourceTimes(SubTrackFilter::isSubTrack(pid) ? pid >> 16 : pid);

    if (SubTrackFilter::isSubTrack(pid))
    {
        // of a transport stream only an HEVC track: its filter puts the pieces a transport stream comes in together
        // to whole pictures, and the filter of H.264 does not
        if (!demuxer || !demuxer->isPidFilterSupported() ||
            (dynamic_cast<TSDemuxer*>(demuxer) != nullptr && codecInfo->codecID != CODEC_V_MPEG4_H265))
            THROW(ERR_INVALID_CODEC_FORMAT, "Unsupported parameter subTrack for format " << extractFileExt(streamName))
        int srcPID = pid >> 16;
        if (demuxer->getPidFilter(srcPID) == nullptr)
        {
            if (codecInfo->codecID == CODEC_V_MPEG4_H264 || codecInfo->codecID == CODEC_V_MPEG4_H264_DEP)
                demuxer->setPidFilter(srcPID, new CombinedH264Filter(srcPID));
            else if (codecInfo->codecID == CODEC_V_MPEG4_H265)
            {
                // A merged dual layer Dolby Vision track, split back into base layer and
                // enhancement layer. subTrack=1 is the base layer, subTrack=2 the enhancement.
                auto dvFilter = new HevcDolbyVisionFilter(srcPID);
                // a picture to make the second layer of a single layer track of. From a Matroska or an MP4 file,
                // whose readers hand the filter whole pictures and say when the file has ended, and from a
                // transport stream, whose reader hands it pieces.
                const bool pieces = dynamic_cast<TSDemuxer*>(demuxer) != nullptr;
                if (pieces)
                    dvFilter->setPieces();
                // Of one file, not of a join (or the clips of a playlist): the HEVC reader starts the count of
                // the pictures again with each file, and the filter is not told where one ends. A single layer
                // track of a join given on two lines is refused as before, as a track that cannot be split.
                const bool oneFile = m_demuxers[streamName].m_iterator == nullptr;
                if (oneFile && (pieces || dynamic_cast<MatroskaDemuxer*>(demuxer) != nullptr ||
                                dynamic_cast<MovDemuxer*>(demuxer) != nullptr))
                    dvFilter->setLayerPicture(dvLayer::picture());
                // If the file was written as profile 8.1 its RPUs were converted, and the disc's
                // own are attached beside them. Load them now, before anything is written, so a
                // file that no longer matches its metadata fails at once instead of half way
                // through authoring a disc.
                loadDvOriginalRpus(demuxer, dvFilter);
                demuxer->setPidFilter(srcPID, dvFilter);
            }
            else
                THROW(ERR_INVALID_CODEC_FORMAT, "Unsupported parameter subTrack for codec " << codecInfo->displayName)
        }
    }

    auto tsDemuxer = dynamic_cast<TSDemuxer*>(demuxer);
    if (tsDemuxer)
    {
        tsDemuxer->setReportDamage();
        auto itr = m_owner.m_mplsStreamMap.find(streamName);
        if (itr != m_owner.m_mplsStreamMap.end())
            tsDemuxer->setMPLSInfo(itr->second.m_playItems);
    }

    // A track copied as it is: every block of it from now on, and in every later file of a join
    if (codecInfo && codecInfo->codecID == CODEC_S_MKVCOPY)
    {
        if (auto* mkv = dynamic_cast<MatroskaDemuxer*>(demuxer))
            mkv->setTrackCopy(pid);
        else if (auto* ps = dynamic_cast<ProgramStreamDemuxer*>(demuxer))
            ps->setRawSubPictures(pid);  // DVD subtitles into a Matroska output
        else if (auto* ts = dynamic_cast<TSDemuxer*>(demuxer))
            ts->setRawTextSt(pid);  // TextST into a Matroska output
        // WebVTT of an MP4 file; the reader is named after "Matroska " and the CodecID
        else if (auto* mov = dynamic_cast<MovDemuxer*>(demuxer))
            mov->setWvttCopy(pid, isWebmVttText(codecInfo->displayName.substr(9)));
    }
    if (const auto shift = m_textStShift.find({streamName, pid}); shift != m_textStShift.end())
        if (tsDemuxer)
            tsDemuxer->setTextStShift(pid, shift->second);
    if (const auto ass = m_assDrawing.find({streamName, pid}); ass != m_assDrawing.end())
        if (auto* mkv = dynamic_cast<MatroskaDemuxer*>(demuxer))
            mkv->setAssDrawing(pid, ass->second);

    if (codecInfo && (codecInfo->codecID == CODEC_S_PGS || codecInfo->codecID == CODEC_S_SUP ||
                      codecInfo->codecID == CODEC_S_SRT || codecInfo->codecID == CODEC_S_MKVCOPY))
        m_demuxers[streamName].m_pids[pid] = DemuxerReadPolicy::drpFragmented;
    else
    {
        m_demuxers[streamName].m_pids[pid] = DemuxerReadPolicy::drpReadSequence;
        m_demuxers[streamName].m_allFragmented = false;
    }
    m_demuxers[streamName].m_pidSet.insert(pid);
    if (codecInfo == nullptr || codecInfo->programName.empty() || codecInfo->programName[0] == 'A')
        m_demuxers[streamName].m_sounds.insert(pid);
    m_readerInfo.insert(std::make_pair(readerID, ReaderInfo(m_demuxers[streamName], pid)));
    return true;
}

void ContainerToReaderWrapper::setFileIterator(const char* streamName, FileNameIterator* itr)
{
    if (m_demuxers[streamName].m_iterator == nullptr)
        m_demuxers[streamName].m_iterator = itr;
}
