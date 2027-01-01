// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include "muxerManager.h"
#include "audioConvert.h"
#include "dvLayerPicture.h"

#include <algorithm>
#include <cmath>
#include <csignal>
#include <filesystem>
#include <functional>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <set>
#include <sstream>
#include <streambuf>
#include <string>
#include <vector>

#include <fs/directory.h>
#include <fs/nameAlias.h>
#include <fs/systemlog.h>
#include "fs/textfile.h"

#include "ac3StreamReader.h"
#include "chapterFile.h"
#include "dvdTitles.h"
#include "flacStreamReader.h"
#include "h264StreamReader.h"
#include "hevcStreamReader.h"
#include "igStreamReader.h"
#include "iso_writer.h"
#include "jsonListing.h"
#include "lpcmStreamReader.h"
#include "matroskaMuxer.h"
#include "mkvCopyStreamReader.h"
#include "mpegStreamReader.h"
#include "scanChecks.h"
#include "singleFileMuxer.h"
#include "subTrackFilter.h"
#include "tsMuxer.h"
#include "utf8Converter.h"
#include "videoCopyStreamReader.h"
#include "vodCoreException.h"

using namespace std;

// static const int SSIF_INTERLEAVE_BLOCKSIZE = 1024 * 1024 * 7;
static constexpr int MAX_FRAME_SIZE = 1200000;  // 1.2m

namespace
{
template <typename TrackTypeFn>
int seekDefaultTrack(const std::vector<StreamInfo>& tracks, std::string& param, TrackTypeFn f)
{
    int trackTypeIdx = 0;
    for (auto&& track : tracks)
    {
        if (f(track))
        {
            auto&& params = track.m_addParams;
            auto it = params.find("default");
            // A track that says default=none is NOT the default track. This used to return the first
            // track that merely carried the key, so default=0 selected it.
            if (it != std::end(params) && !defaultParamMeansNo(it->second))
            {
                param = it->second;
                return trackTypeIdx;
            }
            ++trackTypeIdx;
        }
    }
    return -1;
}

// A time of the mux as the output gives it, from the first picture of the video; a time before it with a minus sign
std::string videoClock(const int64_t internal)
{
    const double seconds = static_cast<double>(internal) / static_cast<double>(INTERNAL_PTS_FREQ);
    return (seconds < 0 ? "-" : "") + floatToTime(std::fabs(seconds));
}

// ** A WARNING FOR A SUBTITLE TRACK TIMED FROM ANOTHER START THAN THE VIDEO. ** A .sup file, a text track drawn into
// pictures, an ASS or SSA track drawn with libass or an .idx/.sub pair can count its times from another start, as a
// .sup timed from the start of a tape at 10:00:00 beside the film, or an .idx made for another cut of the film, and it
// was muxed so without a word: its subtitles came after the end of the film, or none of them while it played. A track
// whose first subtitle is after the end of the video, or none of whose subtitles is shown while the video plays, is
// now warned about once at the end of the mux; nothing written changes. A subtitle shown from before the video to
// after its end is taken as shown while it plays, and a late first subtitle inside the video gives no warning.
void warnSubtitlesOutsideVideo(std::map<int, std::vector<int64_t>>& tracks, const int64_t from, const int64_t to)
{
    if (from < 0 || to <= from)
        return;
    for (auto& [track, times] : tracks)
    {
        if (times.empty())
            continue;
        std::sort(times.begin(), times.end());
        bool shown = false;
        for (size_t i = 0; i < times.size() && !shown; ++i)
            shown =
                (times[i] >= from && times[i] < to) || (times[i] < from && i + 1 < times.size() && times[i + 1] >= to);
        if (times.front() >= to)
            LTRACE(LT_WARN, 2,
                   "Warning: track "
                       << track << ": its first subtitle is at " << videoClock(times.front() - from)
                       << ", after the end of the video (" << videoClock(to - from)
                       << "); its times may count from another start. Give timeshift= on its line to move them.");
        else if (!shown)
            LTRACE(LT_WARN, 2,
                   "Warning: track "
                       << track << ": none of its subtitles is shown while the video plays (" << videoClock(0) << " to "
                       << videoClock(to - from) << "); they are at " << videoClock(times.front() - from) << " to "
                       << videoClock(times.back() - from)
                       << ", and their times may count from another start. Give timeshift= on its line to move them.");
    }
}
}  // namespace

MuxerManager::MuxerManager(const BufferedReaderManager& readManager, AbstractMuxerFactory& factory)
    : m_metaDemuxer(readManager), m_readManager(readManager), m_factory(factory)
{
    m_asyncMode = true;
    m_cutStart = 0;
    m_cutEnd = 0;
    m_allowStereoMux = false;
    m_interleave = false;
    m_subBlockFinished = false;
    m_mainBlockFinished = false;
    m_ptsOffset = 54000000ll;
    m_mvcBaseViewR = false;
    m_extraIsoBlocks = 0;
    m_bluRayMode = false;
    m_demuxMode = false;
}

MuxerManager::~MuxerManager() = default;

// The order in which the streams go to a transport stream muxer. The muxer takes a Dolby Vision stream for the
// enhancement layer only when a base layer came before it (tsMuxer.cpp, the PID rule), so a meta file that lists
// the enhancement layer first put the 1080p layer on 0x1011, where a player looks for the primary video, and the
// 4K base after it. The layers are told apart by what they ARE: the base layer of a dual layer disc carries no
// Dolby Vision data, the enhancement layer does, and it is never larger than its base. When the first primary
// HEVC video carries Dolby Vision and a later one carries none and is at least as wide, that later one goes first.
// Every other stream keeps its place, and a meta file in the usual order is muxed exactly as before.
static std::vector<size_t> transportStreamAddOrder(const std::vector<StreamInfo>& ci,
                                                   const std::vector<StreamDiscoveryData>& dd)
{
    std::vector<size_t> order(ci.size());
    for (size_t i = 0; i < ci.size(); ++i) order[i] = i;

    // The base is the first later primary HEVC video that is WIDER than the first Dolby Vision one, with or without
    // Dolby Vision data of its own (a base whose RPU was not taken out still carries it). One only as wide is no base
    // of it: a profile 8.1 picture listed before a plain one of the same size went to the enhancement layer PID.
    const auto primaryHevc = [&](const size_t i)
    {
        AbstractStreamReader* reader = ci[i].m_streamReader;
        return dynamic_cast<HEVCStreamReader*>(reader) != nullptr && !reader->isSecondary() && !ci[i].m_isSubStream;
    };
    // The width the probe found: the readers have not parsed a picture yet when the order is decided, so theirs was 0
    // here and a test on it never held. Through the base class: the HEVC reader keeps its own protected.
    const auto width = [&](const size_t i) -> int64_t
    {
        if (i < dd.size() && dd[i].discovered && dd[i].width > 0)
            return dd[i].width;
        return dynamic_cast<MPEGStreamReader*>(ci[i].m_streamReader)->getStreamWidth();
    };
    size_t dv = ci.size();
    for (size_t i = 0; i < ci.size() && dv == ci.size(); ++i)
        if (primaryHevc(i))
        {
            if (ci[i].m_streamReader->getStreamHDR() != 4)
                return order;  // a primary video without Dolby Vision comes first: the usual order
            // A first stream whose RPU says single layer (profile 8.1: HevcDvRpuUnit) is a picture of its own, not an
            // enhancement layer listed early.
            if (const auto* hevc = dynamic_cast<HEVCStreamReader*>(ci[i].m_streamReader);
                hevc != nullptr && hevc->dvRpuElPresent() == 0)
                return order;
            dv = i;
        }
    if (dv == ci.size())
        return order;
    size_t base = ci.size();
    for (size_t i = dv + 1; i < ci.size() && base == ci.size(); ++i)
        if (primaryHevc(i) && width(i) > width(dv))
            base = i;
    if (base == ci.size())
        return order;

    order.erase(order.begin() + static_cast<std::ptrdiff_t>(base));
    order.insert(order.begin() + static_cast<std::ptrdiff_t>(dv), base);
    LTRACE(LT_INFO, 2,
           "Dolby Vision: the enhancement layer (track "
               << ci[dv].m_streamReader->getStreamIndex() << ") is listed before its base layer (track "
               << ci[base].m_streamReader->getStreamIndex() << "). The base layer is muxed as the primary video.");
    return order;
}

static bool isFontExt(const std::string& ext)
{
    static const std::set<std::string> fonts = {".ttf", ".otf", ".ttc", ".otc", ".pfb", ".pfa", ".woff", ".woff2"};
    return fonts.count(ext) != 0;
}

std::vector<std::string> MuxerManager::filesRead() const
{
    std::vector<std::string> names;
    std::set<std::string> known;
    const auto add = [&](const std::string& given)
    {
        // a file read under a second name, as a transport stream named .mpg (nameAlias), is given by its own
        std::string name = nameAlias::resolve(given);
#ifdef _WIN32
        // a name put together of a folder and a file can hold both kinds of separator: one kind in the messages
        if (name.find('/') != std::string::npos && name.find('\\') != std::string::npos)
            name = toNativeSeparators(name);
#endif
        if (!name.empty() && known.insert(name).second)
            names.push_back(name);
    };
    const auto addFile = [&](const std::string& value)
    {
        const std::string name = unquoteStr(trimStr(value));
        std::error_code ec;
        if (!name.empty() && std::filesystem::is_regular_file(filesystemName(name), ec))
            add(name);
    };
    for (const auto& si : getStreamInfo())
    {
        for (const std::string& part : splitQuotedStr(si.m_fullStreamName.c_str(), '+')) add(unquoteStr(trimStr(part)));
        for (const std::string& name : si.m_sourceFiles) add(name);
        // the fonts of fonts-dir are read when the subtitles are drawn
        if (const auto fonts = si.m_addParams.find("fonts-dir"); fonts != si.m_addParams.end())
        {
            std::error_code ec;
            std::filesystem::directory_iterator it(filesystemName(unquoteStr(fonts->second)), ec);
            for (; !ec && it != std::filesystem::directory_iterator(); it.increment(ec))
                if (const std::u8string ext = it->path().extension().u8string();
                    isFontExt(strToLowerCase(std::string(ext.begin(), ext.end()))))
                {
                    const std::u8string name = it->path().u8string();
                    addFile(std::string(name.begin(), name.end()));
                }
        }
    }
    // what has been read so far: the sound of merge-ac3-file, the chapter file, the playlists, the pictures of
    // --meta-dir, the source of a converted track
    for (const std::string& name : readFiles::names()) add(name);
    // the .idx beside a .sub
    for (size_t i = 0, sources = names.size(); i < sources; ++i)
        if (const std::string name = names[i];
            name.size() > 4 && strToLowerCase(name.substr(name.size() - 4)) == ".sub")
            for (const char* ext : {".idx", ".IDX", ".Idx"}) addFile(name.substr(0, name.size() - 4) + ext);
        // the clip information of a disc's clip
        else if (const std::string inFolder = extractFileDir(name);
                 inFolder.size() > 7 && strToUpperCase(inFolder.substr(inFolder.size() - 7, 6)) == "STREAM")
            addFile(inFolder.substr(0, inFolder.size() - 7) + "CLIPINF" + inFolder.back() +
                    extractFileName(name.substr(0, name.rfind('.'))) + ".clpi");
    addFile(m_metaFileName);
    addFile(m_ffmpeg);
    return names;
}

std::string MuxerManager::sourceSameAs(const std::string& fileName) const
{
    std::error_code ec;
    const std::filesystem::path out(filesystemName(fileName));
    if (!std::filesystem::exists(out, ec))
        return {};
    for (const std::string& name : filesRead())
        if (std::filesystem::equivalent(std::filesystem::path(filesystemName(name)), out, ec) && !ec)
            return name;
    return {};
}

void MuxerManager::preinitMux(const std::string& outFileName, FileFactory* fileFactory)
{
    // Blu-ray navigation needs the mux start time at or above 524280 ticks of the 45 kHz
    // clock (11.65 s). Below that, players subtract the decoder preroll from timestamps
    // near zero and their 32-bit 45 kHz registers underflow, so skipping back to the start
    // of the disc fails. No disc measured starts lower (the lowest start at exactly
    // 524280). Raise a lower explicit value for every output except plain *.ts; an absent
    // --start-time already falls back to the safe 600 s default before this point.
    static constexpr int64_t MIN_BD_PTS_OFFSET = 524280ll * 2;  // 45 kHz -> 90 kHz ticks
    // Only a transport-stream mux carries this offset at all. Matroska and the single-file
    // muxers ignore m_ptsOffset, so warning about Blu-ray navigation and rewriting the value
    // for a .mkv would be noise about something that cannot happen.
    const std::string outExt = strToLowerCase(extractFileExt(outFileName));
    const bool tsFamilyOutput =
        outExt != "mkv" && outExt != "mka" && outExt != "mks" && outExt != "mk3d" && outExt != "webm" && outExt != "ts";
    if (!m_demuxMode && tsFamilyOutput && m_ptsOffset < MIN_BD_PTS_OFFSET)
    {
        LTRACE(LT_WARN, 2,
               "--start-time below 524280 (45 kHz clock) breaks Blu-ray navigation; raised to 524280 (11.65 s)");
        m_ptsOffset = MIN_BD_PTS_OFFSET;
    }

    vector<StreamInfo>& ci = m_metaDemuxer.getCodecInfo();

    // A negative timeshift moves a track EARLIER, and if it moves it past the start of the mux
    // the timestamp goes below zero. A PTS field is 33 bits and has no sign, so what got written
    // was the value wrapped round: an audio track asked for 827 ms early against a start time of
    // zero came out at 8,589,860,162, which is 95,442 s, more than a day after the picture. The
    // mux reported success.
    //
    // Move the start of the mux instead. Every track moves by the same amount, so the offset the
    // user asked for between them is exactly what they get, and only the absolute start changes,
    // which is the thing that could not be honoured in the first place.
    checkTimeshiftFitsClock();  // also here, for an output that is not a disc
    int64_t mostNegativeShift = 0;
    for (const StreamInfo& si : ci)
        if (si.m_timeShift < mostNegativeShift)
            mostNegativeShift = si.m_timeShift;
    if (mostNegativeShift < 0)
    {
        static constexpr int64_t INTERNAL_PER_90KHZ = INTERNAL_PTS_FREQ / 90000;
        const int64_t needed = (-mostNegativeShift + INTERNAL_PER_90KHZ - 1) / INTERNAL_PER_90KHZ;
        if (m_ptsOffset < needed)
        {
            LTRACE(LT_WARN, 2,
                   "Warning: a timeshift of " << -(mostNegativeShift / (INTERNAL_PTS_FREQ / 1000))
                                              << " ms starts a track before the start of the mux, which cannot be "
                                                 "written. Raising the start time from "
                                              << m_ptsOffset << " to " << needed
                                              << " (90 kHz clock) so it fits. Use --start-time to choose your own.");
            m_ptsOffset = needed;
        }
    }

    bool mvcTrackFirst = false;
    bool firstH264Track = true;
    for (const StreamInfo& si : ci)
    {
        const auto h264Reader = dynamic_cast<H264StreamReader*>(si.m_streamReader);
        if (h264Reader)
        {
            h264Reader->setStartPTS(m_ptsOffset);
            if (firstH264Track)
            {
                if (si.m_isSubStream)
                    mvcTrackFirst = true;
                firstH264Track = false;
            }
        }
        if (si.m_isSubStream && m_allowStereoMux)
        {
            if (!m_subMuxer)
            {
                m_subMuxer = m_factory.newInstance(this);
                const auto tsMuxer = dynamic_cast<TSMuxer*>(m_subMuxer.get());
                if (tsMuxer)
                    tsMuxer->setPtsOffset(m_ptsOffset);
                m_subMuxer->parseMuxOpt(m_muxOpts);
            }
        }
        else
        {
            if (!m_mainMuxer)
            {
                m_mainMuxer = m_factory.newInstance(this);
                const auto tsMuxer = dynamic_cast<TSMuxer*>(m_mainMuxer.get());
                if (tsMuxer)
                    tsMuxer->setPtsOffset(m_ptsOffset);
                m_mainMuxer->parseMuxOpt(m_muxOpts);
                m_mainMuxer->setSourceExtras(m_metaDemuxer.getTitle(), m_metaDemuxer.getPassThroughAttachments(),
                                             m_metaDemuxer.getGlobalTags());
                m_mainMuxer->setSourceTrackTags(m_metaDemuxer.getTrackTagsByStream());
                m_mainMuxer->setSourceBlockAdditions(m_metaDemuxer.getBlockAdditionInfoByStream());
                // --keep-editions: the source's chapters, every edition of them, and its segment identity, as they
                // stand. They are times on the file's own timeline, which a cut would move, and they replace the
                // chapters the output would otherwise get.
                if (auto* const mkv = dynamic_cast<MatroskaMuxer*>(m_mainMuxer.get()))
                    mkv->setRightEyeFirst(isMvcBaseViewR());
                if (m_keepEditions)
                {
                    auto* const mkv = dynamic_cast<MatroskaMuxer*>(m_mainMuxer.get());
                    if (!mkv)
                        THROW(ERR_USAGE, "--keep-editions applies to a Matroska output (.mkv) only.")
                    if (m_cutStart > 0 || m_cutEnd > 0)
                        THROW(ERR_USAGE,
                              "--keep-editions keeps the source's chapter times, which a cut would move. "
                              "Leave out --cut-start and --cut-end, or --keep-editions.")
                    if (!m_chapters.empty())
                        THROW(ERR_USAGE,
                              "--keep-editions keeps the source's own chapters, and cannot be used with "
                              "--custom-chapters or --chapters-file.")
                    // --no-chapters was ignored without a word, and the chapters kept
                    if (m_noChaptersTyped)
                        THROW(ERR_USAGE,
                              "--keep-editions keeps the source's own chapters, and --no-chapters leaves them out: "
                              "use one of the two.")
                    // An MP4 source was taken: the option kept nothing, and its chapters were left out as well.
                    bool fromMatroska = false;
                    for (const auto& si : m_metaDemuxer.getStreamInfo())
                    {
                        const std::vector<std::string> parts = splitQuotedStr(si.m_fullStreamName.c_str(), '+');
                        const std::string ext = parts.empty()
                                                    ? std::string()
                                                    : strToUpperCase(extractFileExt(unquoteStr(trimStr(parts[0]))));
                        fromMatroska = fromMatroska || ext == "MKV" || ext == "MKA" || ext == "MKS" || ext == "MK3D" ||
                                       ext == "WEBM";
                    }
                    if (!fromMatroska)
                        THROW(ERR_USAGE,
                              "--keep-editions keeps the editions of a Matroska source, and no track "
                              "here comes from a Matroska file. Leave it out.")
                    // A Matroska source without editions has nothing to keep, and nothing said so
                    if (m_metaDemuxer.getSourceEditions().chapters.empty())
                        LTRACE(LT_WARN, 2,
                               "Warning: --keep-editions: the Matroska source has no chapters or editions, so there "
                               "is nothing to keep.");
                    mkv->setSourceEditions(m_metaDemuxer.getSourceEditions());
                }
                // Now that the muxer exists it can be given the chapter list main() supplied.
                // With no --custom-chapters, fall back to whatever the source container carries,
                // the same way a source language fills in for a missing lang=. An MKV with its
                // own chapter list used to lose every mark on a remux. --no-chapters turns this
                // off (see sourceChapters).
                const bool fromSource = m_chapters.empty();
                takeChapters();
                if (fromSource)
                {
                    // A Matroska output also gets every edition of a Matroska source, and its hidden and nested
                    // chapters, moved by the cut the same way (MatroskaMuxer::setSourceChapterTree). Also when the
                    // default edition shows nothing: its chapters all hidden, the other editions were lost with it.
                    if (auto* const mkv = dynamic_cast<MatroskaMuxer*>(m_mainMuxer.get()); mkv && !m_noChapters)
                    {
                        const auto toNano = [](const int64_t pts) {
                            return static_cast<int64_t>(
                                static_cast<double>(pts) * 1e9 / static_cast<double>(INTERNAL_PTS_FREQ) + 0.5);
                        };
                        mkv->setSourceChapterTree(m_metaDemuxer.getPlainMatroskaChapters(),
                                                  m_cutStart > 0 ? toNano(m_cutStart) : 0,
                                                  m_cutEnd > 0 ? toNano(m_cutEnd) : INT64_MAX);
                    }
                }
                if (!m_chapters.empty())
                {
                    m_mainMuxer->setChapters(m_chapters);
                    m_mainMuxer->setChapterInfo(m_chapterInfo);
                }
            }
        }
    }
    // The second view of 3D video (subClip=, or an MVC dependent view) goes to a muxer of its own beside the one of the
    // first view. With only such tracks there was no muxer for the first view, and the mux crashed after the whole
    // source had been read.
    if (m_subMuxer && !m_mainMuxer)
        THROW(ERR_USAGE,
              "Every track of the meta file is the second view of 3D video (subClip= or an MVC dependent view), so "
              "there is nothing for the first view. Add the track of the first view, or leave subClip= out.")

    if (m_mainMuxer)
    {
        m_mainMuxer->setFileName(outFileName, fileFactory);
        // m_mainMuxer->openDstFile();
    }

    if (m_subMuxer)
    {
        m_subMuxer->setFileName(outFileName, fileFactory);
        if (strEndWith(strToLowerCase(outFileName), ".ssif"))
        {
            m_interleave = true;
        }
        else
        {
            m_subMuxer->setFileName(m_subMuxer->getNextName(outFileName), fileFactory);
            if (fileFactory && fileFactory->isVirtualFS())
                m_interleave = true;
        }
        m_subMuxer->setBlockMuxMode(SUB_INTERLEAVE_BLOCKSIZE - MAX_FRAME_SIZE, BLURAY_SECTOR_SIZE);
        if (m_mainMuxer)
            m_mainMuxer->setBlockMuxMode(MAIN_INTERLEAVE_BLOCKSIZE - MAX_FRAME_SIZE, BLURAY_SECTOR_SIZE);
    }

    if (m_subMuxer && m_mainMuxer)
    {
        m_subMuxer->setSubMode(m_mainMuxer.get(), mvcTrackFirst);
        m_mainMuxer->setMasterMode(m_subMuxer.get(), !mvcTrackFirst);
    }

    // A codec only a Matroska file carries, refused with that reason before the muxer is given the track: the muxer of
    // a transport stream refused it first, as "Unsupported codec A_ALAC for TS/M2TS muxing."
    checkMatroskaOnlyCodecs(ci, m_demuxMode || !dynamic_cast<MatroskaMuxer*>(m_mainMuxer.get()));

    checkIgTracks(ci);

    // Every stream is read before any is given to a muxer, so that the order they are given in can depend on what
    // each one is (transportStreamAddOrder).
    if (dynamic_cast<TSMuxer*>(m_mainMuxer.get()) != nullptr)
        nameLpcmOutput(ci);
    for (size_t i = 0; i < ci.size(); ++i)
    {
        StreamInfo& si = ci[i];
        if (!m_firstBlocksRead)
            si.read();

        // Apply discovery-phase metadata to the stream reader so that
        // getTSDescriptor(), getStreamInfo(), etc. have correct values
        // from the very first packet (channels, sample rate, codec-private,
        // resolution, FPS, etc.).
        if (i < m_discoveryData.size() && m_discoveryData[i].discovered)
        {
            si.m_streamReader->applyDiscoveryData(m_discoveryData[i]);
        }
        else if (auto* ac3 = dynamic_cast<AC3StreamReader*>(si.m_streamReader))
            ac3->lookForTrueHD();
    }

    // drop-ac3-core leaves the AC-3 core out of a TrueHD track. On AC-3 or Dolby Digital Plus it did nothing, and said
    // nothing: the E-AC-3 part of a disc's Dolby Digital Plus only adds to its core and cannot be played without it.
    // TrueHD is known from the probe here; the reader finds it out only as it reads on.
    for (size_t i = 0; i < ci.size(); ++i)
    {
        const StreamInfo& si = ci[i];
        const bool trueHD = i < m_discoveryData.size() && m_discoveryData[i].discovered && m_discoveryData[i].isTrueHD;
        // split-ac3-core works on a demux only (SingleFileMuxer says when the track has no pair to split), and
        // drop-ac3-core on a Matroska output or a demux: a TS or a disc keeps the core, which is what a player needs.
        // Both were ignored there without a word.
        if (!m_demuxMode && si.m_addParams.count("split-ac3-core"))
            LTRACE(LT_WARN, 2,
                   "Warning: split-ac3-core is used on a demux only, and is ignored for track "
                       << si.m_streamReader->getStreamIndex() << ". Add --demux to get the .thd and .ac3 files.");
        std::string kept;
        if (!m_demuxMode && dynamic_cast<TSMuxer*>(m_mainMuxer.get()) != nullptr)
            kept = "Warning: drop-ac3-core is used for a Matroska output or a demux only. It is ignored for track " +
                   std::to_string(si.m_streamReader->getStreamIndex()) +
                   ": a TS or a Blu-ray keeps the AC-3 core of a TrueHD track, as a player needs it.";
        if (!kept.empty() && si.m_addParams.count("drop-ac3-core") && trueHD && si.m_codec != "A_MLP")
            LTRACE(LT_WARN, 2, kept);
        // Every track that is not TrueHD is told so: only AC-3 and Dolby Digital Plus were, and DTS, AAC or LPCM
        // took the parameter without a word. With down-to-ac3 the track is not kept
        // whole, as the warning said: the core is kept alone.
        if (!si.m_addParams.count("drop-ac3-core") || trueHD || si.m_codec == "A_MLP")
            continue;
        auto* ac3 = dynamic_cast<AC3StreamReader*>(si.m_streamReader);
        if (ac3 != nullptr && ac3->isTrueHD())
            continue;
        std::string rest;
        if (ac3 == nullptr)
            rest = " It is ignored.";
        else if (si.m_addParams.count("down-to-ac3"))
            rest = " It is ignored; down-to-ac3 keeps the AC-3 core alone.";
        else
            rest =
                " It is ignored, and the track is kept whole. If the track is Dolby Digital Plus with an AC-3 core, "
                "down-to-ac3 keeps the core alone; the E-AC-3 part cannot be played without it.";
        const std::string isNot = "Warning: drop-ac3-core applies to TrueHD only, and track " +
                                  std::to_string(si.m_streamReader->getStreamIndex()) + " is not TrueHD." + rest;
        // a track that begins in a later file of a join is not read yet: its reader says so once it is
        if (ac3 != nullptr)
            ac3->sayWhenKnown(kept, isNot);
        else
            LTRACE(LT_WARN, 2, isNot);
    }

    std::vector<size_t> order(ci.size());
    for (size_t i = 0; i < ci.size(); ++i) order[i] = i;
    if (dynamic_cast<TSMuxer*>(m_mainMuxer.get()) != nullptr)
        order = transportStreamAddOrder(ci, m_discoveryData);

    for (const size_t i : order)
    {
        StreamInfo& si = ci[i];

        // A player seeks a disc through the EP map of its clips, and an H.264 picture gets an entry there only where
        // its group carries the parameter sets (TSMuxer, needSPSForSplit). A stream from MP4 or Matroska holds them
        // once, ahead of its first picture, so a disc made from one had a single entry and could not be seeked: the
        // picture froze or the player started over (#646). For disc output they are now repeated before each key
        // frame where the stream does not repeat them itself, which is what contSPS asks for. A stream that does
        // repeat them, as every disc does, is left exactly as it is. The second view of a 3D stream keeps its own rule.
        if (m_bluRayMode)
        {
            auto* h264 = dynamic_cast<H264StreamReader*>(si.m_streamReader);
            if (h264 != nullptr && !h264->isSubStream())
                h264->setH264SPSCont(true);
        }

        // A language taken from the source container travels under its own key. An explicit lang=
        // is already in m_addParams and must win, so only fill the gap. Keeping it out of "lang"
        // is what stops SingleFileMuxer from renaming demuxed files: that muxer reads only "lang"
        // and never sees this one.
        //
        // In the form asked for with --lang-codes, terminological unless said otherwise, as the track list shows it and
        // as the window writes it. The code went on as the source spelled it, so a Matroska track tagged "ger" became
        // "ger" on a disc from the command line and "deu" from the window. The discs measured all carry the
        // terminological form. A BCP 47 tag the source had travels beside it, for Matroska output. A language typed
        // into the file name of a raw stream is written as typed, as the listing shows it and as USAGE says: ger in a
        // name was listed as ger and written as deu.
        if (!si.m_lang.empty() && si.m_addParams.find("lang") == si.m_addParams.end())
        {
            si.m_addParams["srclang"] = si.m_langFromName ? si.m_lang : applyLangCodeStyle(si.m_lang);
            if (!si.m_langBCP47.empty())
                si.m_addParams["srclangbcp47"] = si.m_langBCP47;
        }

        if (si.m_isSubStream && m_allowStereoMux)
        {
            m_subStreamIndex.insert(si.m_streamReader->getStreamIndex());
            m_subMuxer->intAddStream(si.m_fullStreamName, si.m_codec, si.m_streamReader->getStreamIndex(),
                                     si.m_addParams, si.m_streamReader);
        }
        else
        {
            m_mainMuxer->intAddStream(si.m_fullStreamName, si.m_codec, si.m_streamReader->getStreamIndex(),
                                      si.m_addParams, si.m_streamReader);
        }
    }

    checkTrackList(ci);

    // A .ssif written directly holds both views of 3D video in one file, which the muxer of the second view writes
    // through the first view's (joinToMasterFile). A split of it went wrong: each view began new parts of its own, and
    // the mux stopped at the third part with "Can't create file", after the first parts had been written. It is refused
    // before anything is written. A Blu-ray folder or an ISO image keeps the views in clips of their own and splits.
    const auto* const mainTs = dynamic_cast<const TSMuxer*>(m_mainMuxer.get());
    if (m_subMuxer && m_interleave && !(fileFactory && fileFactory->isVirtualFS()) && mainTs && mainTs->isSplitting())
        THROW(ERR_USAGE,
              "A .ssif output cannot be split. Leave out the split options, or write a Blu-ray folder or "
              "an ISO image (--blu-ray), whose clips are split instead.")

    if (m_mainMuxer)
        m_mainMuxer->openDstFile();
    if (m_subMuxer)
    {
        if (!m_interleave || (fileFactory && fileFactory->isVirtualFS()))
            m_subMuxer->openDstFile();
        else
            m_subMuxer->joinToMasterFile();  // direct ssif writing
    }
}

// subTrack= on HEVC splits a merged dual layer Dolby Vision track into its base and enhancement layer, and the split
// refuses a track with no enhancement layer at its first packets (hevcDolbyVisionFilter.cpp). The first block of every
// stream is read when the mux begins (preinitMux), which for a disc is after its folders are made, so a refusal left
// an empty folder tree. When such a line is there, the first blocks are read here instead, before anything is made.
void MuxerManager::checkTimeshiftFitsClock()
{
    // Only a transport stream (a TS, an M2TS, a disc) has that clock: Matroska keeps the shift in its own times and a
    // demux writes no times at all, and both were refused all the same
    if (dynamic_cast<TSMuxerFactory*>(&m_factory) == nullptr)
        return;
    const std::vector<StreamInfo>& ci = m_metaDemuxer.getStreamInfo();
    // A negative timeshift raises the start of the mux by what it needs (preinitMux). The 90 kHz clock of a transport
    // stream wraps after 2^33 ticks, about 26.5 hours, and the raise had no bound: a timeshift of -95440 s put the
    // start so high that the times of a 10 s clip wrapped round halfway through it, and went backwards there.
    int64_t mostNegativeShift = 0;
    for (const StreamInfo& si : ci) mostNegativeShift = std::min(mostNegativeShift, si.m_timeShift);
    if (mostNegativeShift < 0)
    {
        static constexpr int64_t CLOCK_WRAP = 1LL << 33;  // 90 kHz ticks
        const int64_t needed = -mostNegativeShift / (INTERNAL_PTS_FREQ / 90000) + 1;
        // The length of the sources where their containers say it; a raw stream does not, and then the start alone
        // may not pass half the clock, which leaves more than 13 hours for the mux itself. A join counts all its
        // files: its first file alone was counted.
        const int64_t length = m_metaDemuxer.statedDurationNano(true) / 1000000 * 90;  // ns to ms to 90 kHz ticks
        if (std::max(needed, m_ptsOffset) + (length > 0 ? length : CLOCK_WRAP / 2) >= CLOCK_WRAP)
            THROW(ERR_USAGE, "A timeshift of " << -(mostNegativeShift / (INTERNAL_PTS_FREQ / 1000))
                                               << " ms needs the start of the mux raised so far that the times would "
                                                  "pass the clock's limit of about 26.5 hours and wrap round. Use a "
                                                  "smaller timeshift.")
    }
    // --start-time and a positive timeshift move the times up as well, and had no bound at all: --start-time=26:30:40
    // and a timeshift of 95440 s wrapped round within the first seconds. The same rule as
    // above: the start, the largest shift and the stated length, or half the clock for a raw stream, stay below it.
    int64_t mostPositiveShift = 0;
    for (const StreamInfo& si : ci) mostPositiveShift = std::max(mostPositiveShift, si.m_timeShift);
    {
        static constexpr int64_t CLOCK_WRAP = 1LL << 33;  // 90 kHz ticks
        const int64_t shift = mostPositiveShift / (INTERNAL_PTS_FREQ / 90000);
        // a join counts all its files where a timeshift or --start-time moves the times up, as above; each file is
        // opened again for it
        const bool moved = shift > 0 || m_ptsOffset != 54000000ll;
        const int64_t length = m_metaDemuxer.statedDurationNano(moved) / 1000000 * 90;  // ns to ms to 90 kHz ticks
        if (m_ptsOffset >= CLOCK_WRAP || shift >= CLOCK_WRAP ||
            m_ptsOffset + shift + (length > 0 ? length : CLOCK_WRAP / 2) >= CLOCK_WRAP)
            THROW(ERR_USAGE, "--start-time (" << m_ptsOffset / 90000 << " s) and a timeshift of "
                                              << mostPositiveShift / (INTERNAL_PTS_FREQ / 1000)
                                              << " ms put the times of the mux past the clock's limit of about 26.5 "
                                                 "hours, where they wrap round. Use a smaller start or timeshift.")
    }
}

void MuxerManager::checkTracksBeforeOutput()
{
    std::vector<StreamInfo>& ci = m_metaDemuxer.getCodecInfo();
    checkMatroskaOnlyCodecs(ci, true);
    checkIgTracks(ci);

    // A disc has 32 PIDs for each kind of stream: primary audio 0x1100 to 0x111F, subtitles 32 from 0x1200 (0x12A0 on
    // an HDR disc), secondary audio from 0x1A00 and secondary video from 0x1B00. The 33rd took the next PID without a
    // word, outside its range, where no player looks for that kind of stream: a 33rd primary audio track got 0x1120.
    if (m_bluRayMode)
    {
        int audio = 0, secondaryAudio = 0, subtitles = 0, secondaryVideo = 0;
        for (const StreamInfo& si : ci)
        {
            const bool secondary = si.m_addParams.find("secondary") != si.m_addParams.end();
            if (si.m_codec.empty() || si.m_isSubStream || si.m_codec == igsCodecInfo.programName)
                continue;
            if (si.m_codec[0] == 'A')
                ++(secondary ? secondaryAudio : audio);
            else if (si.m_codec[0] == 'S')
                ++subtitles;
            else if (si.m_codec[0] == 'V' && secondary)
                ++secondaryVideo;
        }
        // --allow-extra-tracks writes them anyway, as before 3.0.0, with a warning: some players show the tracks
        // past the 32nd, others leave them out. A playlist counts each kind in one byte, so 255 stays the limit.
        for (const auto& [count, kind] : {std::pair<int, const char*>{audio, "audio"},
                                          {secondaryAudio, "secondary audio"},
                                          {subtitles, "subtitle"},
                                          {secondaryVideo, "secondary video"}})
        {
            if (count <= 32)
                continue;
            if (count > 255)
                THROW(ERR_USAGE, "A Blu-ray playlist holds at most 255 " << kind << " tracks, and " << count
                                                                         << " were given. Leave out " << count - 255
                                                                         << " of them.")
            if (!m_allowExtraTracks)
                THROW(ERR_USAGE, "A Blu-ray disc holds at most 32 "
                                     << kind << " tracks, and " << count << " were given. Leave out " << count - 32
                                     << " of them, or add --allow-extra-tracks to the MUXOPT line to write them "
                                        "anyway: some players show the tracks past the 32nd, others leave them out.")
            LTRACE(LT_WARN, 2,
                   "Warning: " << count << " " << kind << " tracks are more than the 32 a Blu-ray disc has numbers for "
                               << "(--allow-extra-tracks): the last " << count - 32
                               << " get numbers outside that range. Some players show them, others leave them out.");
        }
    }
    checkTimeshiftFitsClock();

    const bool hevcSplit =
        std::any_of(ci.begin(), ci.end(), [](const StreamInfo& si)
                    { return SubTrackFilter::isSubTrack(si.m_pid) && si.m_codec == hevcCodecInfo.programName; });
    // PCM of an MP4 or MOV file is found to be floating point, which is refused, at its first packet: a disc or a
    // demux had made its folders by then, and left them empty. Its first block is read here as well.
    const bool movPcm =
        std::any_of(ci.begin(), ci.end(),
                    [](const StreamInfo& si)
                    {
                        const std::string ext = strToLowerCase(extractFileExt(si.m_streamName));
                        return si.m_codec == "A_LPCM" && (ext == "mp4" || ext == "mov" || ext == "m4a" || ext == "m4v");
                    });
    // A WAV whose speakers no Blu-ray LPCM layout has is refused for a disc and a TS, and taken by a demux and a
    // Matroska output. Its header is read with its first block, before the folders of a disc are made.
    const bool lpcm = !m_demuxMode && std::any_of(ci.begin(), ci.end(), [](const StreamInfo& si)
                                                  { return si.m_codec == lpcmCodecInfo.programName; });
    nameLpcmOutput(ci);
    if ((hevcSplit || movPcm || lpcm) && !m_firstBlocksRead)
    {
        // The probe refuses a split of a track that holds no enhancement layer, by what the track holds; the first
        // blocks below are refused by the subTrack filter only after 32 pictures without one.
        if (!m_discovered)
        {
            m_discoveryData = m_metaDemuxer.discoverStreams();
            m_discovered = true;
        }
        for (StreamInfo& si : ci) si.read();
        m_firstBlocksRead = true;
    }
    if (!m_demuxMode)
        for (const StreamInfo& si : ci)
            if (const auto* reader = dynamic_cast<const LPCMStreamReader*>(si.m_streamReader);
                reader && !reader->discRateRefusal().empty())
                THROW(ERR_USAGE, reader->discRateRefusal())
            else if (reader && !reader->discLayoutRefusal().empty())
                THROW(ERR_USAGE, reader->discLayoutRefusal()
                                     << " Convert it to stereo, 5.1 or 7.1 before muxing it to "
                                     << (m_bluRayMode ? (m_avchdMode ? "an AVCHD disc." : "a Blu-ray disc.")
                                                      : "a transport stream."))
}

void MuxerManager::nameLpcmOutput(const std::vector<StreamInfo>& ci) const
{
    if (m_demuxMode)
        return;
    for (const StreamInfo& si : ci)
        if (auto* reader = dynamic_cast<LPCMStreamReader*>(si.m_streamReader))
            reader->setDiscOutputName(m_bluRayMode ? (m_avchdMode ? "an AVCHD disc" : "a Blu-ray disc")
                                                   : "a transport stream");
}

void MuxerManager::checkTrackList(const vector<StreamInfo>& ci) const
{
    checkMatroskaOnlyCodecs(ci, m_demuxMode || !dynamic_cast<MatroskaMuxer*>(m_mainMuxer.get()));
    // w64 names the file a demux writes for an LPCM track. On any other track, or on a mux, it did nothing, without a
    // word.
    for (const StreamInfo& si : ci)
        if (si.m_addParams.count("w64"))
        {
            if (si.m_codec != lpcmCodecInfo.programName)
                LTRACE(LT_WARN, 2,
                       "Warning: w64 applies to an A_LPCM track only, and is ignored for this " << si.m_codec
                                                                                                << " track.");
            else if (!m_demuxMode)
                LTRACE(LT_WARN, 2, "Warning: w64 applies to a demux only (--demux), and is ignored for this mux.");
        }
    if (m_demuxMode)
        return;
    checkOtherTracks(ci);
}

// VP8, VP9, Vorbis, FLAC and ALAC have no form in a transport stream or on a Blu-ray disc: a Matroska output is the
// only one that can carry them. A demux writes VP8 and VP9 into an IVF file, Vorbis into an Ogg file and FLAC into a
// .flac file; only ALAC has no file of its own. FLAC was refused by the transport stream writer, after the folders
// of a disc or an ISO image of the same name had been made.
// The refusal said of all of them that a demux has no file to write them to, also where a demux writes one: VP9 to a
// disc was told so, and the demux of the same line works. It now says what a demux does for the codec at hand.
void MuxerManager::checkMatroskaOnlyCodecs(const vector<StreamInfo>& ci, const bool notMatroska) const
{
    if (notMatroska)
        for (const StreamInfo& si : ci)
            for (const CodecInfo* only : {&vp8CodecInfo, &vp9CodecInfo, &vorbisCodecInfo, &flacCodecInfo,
                                          &alacCodecInfo, &mpeg4AspCodecInfo, &proresCodecInfo, &wavpackCodecInfo})
            {
                const bool demuxWrites =
                    only != &alacCodecInfo && only != &mpeg4AspCodecInfo && only != &proresCodecInfo;
                if (si.m_codec != only->programName || (m_demuxMode && demuxWrites))
                    continue;
                if (m_demuxMode)
                    THROW(ERR_USAGE, only->displayName
                                         << " can only be muxed into a Matroska file (.mkv): a demux has no file "
                                            "of its own to write it to. Choose MKV output, or leave the track out.")
                // sound: converted (audioConvert) it goes into a transport stream or onto a disc
                THROW(ERR_USAGE, only->displayName
                                     << " can only be muxed into a Matroska file (.mkv). It has no form in a "
                                        "transport stream or on a Blu-ray disc. Choose MKV output"
                                     << (demuxWrites ? ", a demux (--demux)" : "") << ", or leave the track out"
                                     << (only->programName[0] == 'A'
                                             ? ", or convert it: convert=ac3 or convert=lpcm on its line, by your "
                                               "ffmpeg (see --ffmpeg)."
                                             : "."))
            }
}

// An IG track is muxed whole or not at all. Refused are the outputs and the kinds of job that have no place for it, and
// the options that would leave out a part of it.
void MuxerManager::checkIgTracks(const vector<StreamInfo>& ci) const
{
    int count = 0;
    bool video = false;
    bool stereo = m_subMuxer != nullptr;
    for (const StreamInfo& si : ci)
    {
        if (si.m_codec == igsCodecInfo.programName)
            ++count;
        else if (!si.m_codec.empty() && si.m_codec[0] == 'V')
            video = true;
        stereo = stereo || si.m_isSubStream || si.m_codec == h264DepCodecInfo.programName;
    }
    if (count == 0)
        return;
    if (!m_demuxMode)
    {
        if (dynamic_cast<MatroskaMuxer*>(m_mainMuxer.get()) != nullptr)
            THROW(ERR_USAGE,
                  "An IG track cannot be muxed into a Matroska file. Choose a TS or M2TS file or a Blu-ray disc, or "
                  "leave the track out.")
        if (m_avchdMode)
            THROW(ERR_USAGE,
                  "An IG track cannot be muxed onto an AVCHD disc. Choose a Blu-ray disc, or leave the track out.")
        if (!video)
            THROW(ERR_USAGE, "An IG track needs a video track in the same job. Add one, or leave the IG track out.")
        if (stereo)
            THROW(ERR_USAGE,
                  "An IG track cannot be muxed together with 3D video. Leave the IG track out, or mux the 2D video "
                  "alone.")
        if (splitAsked())
            THROW(ERR_USAGE,
                  "An output with an IG track cannot be split. Leave out the --split option, or the IG track.")
        if (count > 32)
            THROW(ERR_USAGE, "At most 32 IG tracks can be muxed, and " << count << " were given. Leave out "
                                                                       << count - 32 << " of them.")
    }
    for (const StreamInfo& si : ci)
    {
        const auto* reader = dynamic_cast<const IGStreamReader*>(si.m_streamReader);
        if (reader == nullptr)
            continue;
        const int64_t first = reader->getFileTimes().firstDecode + si.m_timeShift;
        if (first < 0)
            THROW(ERR_USAGE, "A timeshift of " << si.m_timeShift / (INTERNAL_PTS_FREQ / 1000)
                                               << " ms puts the start of the IG track " << si.m_streamName
                                               << " before 0. Use one nearer to 0.")
        // a cut at 0 (--cut-at-key, m_cutFromZero) keeps every track from 0. A --cut-at-key cut not moved yet (a demux
        // checks its tracks first) is checked once it has been, in preinitMux.
        if ((m_cutStart > 0 && !(m_cutAtKey && !m_cutKeySearched) && first < (m_cutFromZero ? 0 : m_cutStart)) ||
            (m_cutEnd > 0 && reader->getFileTimes().lastPresent + si.m_timeShift >= m_cutEnd))
            THROW(ERR_USAGE, "The cut would leave out a part of the IG track "
                                 << si.m_streamName << ". Leave out --cut-start and --cut-end, or the IG track.")
    }
}

void MuxerManager::checkOtherTracks(const vector<StreamInfo>& ci) const
{
    bool avcFound = false;
    bool mvcFound = false;
    // ** THE SECOND VIEW OF 3D VIDEO ALONE IS REFUSED WHATEVER ITS LINE CALLS IT. ** The refusal at the end goes by the
    // codec a line names. A line that called the second view V_MPEG4/ISO/AVC (its part of a Matroska track with
    // subTrack=1, an .mvc file, its stream of a transport stream) passed, and the view was muxed alone, without a
    // word, into a file or onto a disc that nothing can decode. The reader says what its first block holds, and such a
    // track is no first view. Beside a first view or other H.264 video it is taken as before.
    bool secondViewAsAvc = false;
    bool aacFound = false;
    bool mlpFound = false;
    bool mlpMergedWithAc3 = false;
    std::vector<std::string> notOnDisc;  // codecs a Blu-ray player cannot play, in the order of the tracks

    for (const StreamInfo& si : ci)
    {
        if (si.m_codec == h264CodecInfo.programName)
        {
            const auto* h264 = dynamic_cast<const H264StreamReader*>(si.m_streamReader);
            if (h264 != nullptr && h264->secondViewAlone())
                secondViewAsAvc = true;
            else
                avcFound = true;
        }
        else if (si.m_codec == h264DepCodecInfo.programName)
            mvcFound = true;
        else if (si.m_codec == aacCodecInfo.programName)
            aacFound = true;
        else if (si.m_codec == mpegAudioCodecInfo.programName)
            notOnDisc.emplace_back("MPEG audio (MP1, MP2 or MP3)");
        // ** OPUS HAS NO FORM ON A DISC. ** A disc's clip information has no stream coding type for it, so its entry
        // there was written without one, and a disc of Opus alone was refused for want of "one audio or video stream"
        // to index, though there was one. It is refused as what it is, as the usage says: TS, MKV and demux only.
        else if (si.m_codec == opusCodecInfo.programName && m_bluRayMode)
            THROW(ERR_USAGE,
                  "Opus has no form on a Blu-ray or AVCHD disc: the clip information of a disc has no "
                  "stream coding type for it. Choose TS or MKV output, leave the track out, or convert it: "
                  "convert=ac3 or convert=lpcm on its line, by your ffmpeg (see --ffmpeg).")
        else if (si.m_codec == vvcCodecInfo.programName)
            notOnDisc.emplace_back("VVC (H.266)");
        // ** AV1 HAS NO FORM ON A DISC EITHER. ** As with Opus, the clip information has no stream coding type for it:
        // a disc of AV1 alone was refused for want of "one audio or video stream" to index, and AV1 beside an audio
        // track ended "Mux successful" with a playlist that has no video entry, a clip information entry of length 0
        // and a line about menus and DVB subtitles. It is refused as what it is.
        else if (si.m_codec == av1CodecInfo.programName && m_bluRayMode)
            THROW(ERR_USAGE,
                  "AV1 has no form on a Blu-ray or AVCHD disc: the clip information of a disc has no stream coding "
                  "type for it, so a disc could not index or list the video. Choose TS or MKV output, or leave the "
                  "track out.")
        else if (si.m_codec == mlpCodecInfo.programName)
        {
            mlpFound = true;
            // TrueHD is BD-compliant when interleaved with an AC-3 core, whether the core
            // comes from another track (merge-ac3-track) or a separate file (merge-ac3-file).
            if (si.m_addParams.find("merge-ac3-track") != si.m_addParams.end() ||
                si.m_addParams.find("merge-ac3-file") != si.m_addParams.end())
                mlpMergedWithAc3 = true;
        }
    }

    // Each warning that applies is printed. They were one chain, so a disc with AAC never heard about a TrueHD
    // track without its core, nor about a single-track Dolby Vision, and MPEG audio, Opus, VVC and AV1, which no
    // Blu-ray player plays either, were not mentioned at all.
    if (m_bluRayMode)
    {
        if (aacFound)
            LTRACE(LT_ERROR, 2,
                   "Warning! AAC codec is not standard for BD disks, the disk will not play in a Blu-ray player.");
        // It named no way out, though there is one: a TrueHD track from a Matroska file usually has its AC-3 core
        // beside it as a track of its own, which is how tsMuxeR writes it, and the merge puts it back.
        if (mlpFound && !mlpMergedWithAc3)
            LTRACE(LT_ERROR, 2,
                   "Warning! MLP codec is not standard for BD disks, the disk will not play in a Blu-ray player. "
                   "A disc carries TrueHD with its AC-3 core on the same stream: add merge-ac3-track=<the AC-3 "
                   "track of the same file> or merge-ac3-file=<AC-3 file> to the A_MLP line, and leave that AC-3 "
                   "out as a track of its own.");
        for (const auto& codec : notOnDisc)
            LTRACE(LT_ERROR, 2,
                   "Warning! " << codec << " is not a Blu-ray format, the disk will not play in a Blu-ray player.");
        if ((V3_flags & DV) && !(V3_flags & BL_TRACK))
            LTRACE(LT_ERROR, 2,
                   "Warning! Dolby Vision Double Layer Single Tracks are not standard for BD disks, the disk will "
                   "not play in a Blu-ray player.");
    }
    // An AVCHD player plays H.264 video with AC-3 or LPCM sound. The codecs a Blu-ray player plays beyond those were
    // taken for an AVCHD disc without a word (decided: a warning, as a Blu-ray disc gets for the codecs it lacks).
    if (m_avchdMode)
    {
        std::vector<std::string> notOnAvchd;
        for (const StreamInfo& si : ci)
        {
            std::string what;
            if (si.m_codec == "V_MPEG-2")
                what = "MPEG-2 video";
            else if (si.m_codec == hevcCodecInfo.programName)
                what = "HEVC (H.265)";
            else if (si.m_codec == "V_MS/VFW/WVC1")
                what = "VC-1";
            else if (si.m_codec == mlpCodecInfo.programName)
                what = "TrueHD";
            else if (si.m_codec == "A_DTS")
                what = "DTS";
            else if (const auto* ac3 = dynamic_cast<const AC3StreamReader*>(si.m_streamReader))
            {
                if (ac3->isTrueHD() && si.m_addParams.find("down-to-ac3") == si.m_addParams.end())
                    what = "TrueHD";
                else if (ac3->isEAC3() && si.m_addParams.find("down-to-ac3") == si.m_addParams.end())
                    what = "E-AC-3 (Dolby Digital Plus)";
            }
            if (!what.empty() && std::find(notOnAvchd.begin(), notOnAvchd.end(), what) == notOnAvchd.end())
                notOnAvchd.push_back(what);
        }
        for (const auto& codec : notOnAvchd)
            LTRACE(LT_ERROR, 2,
                   "Warning! " << codec
                               << " is not an AVCHD format, the disk will not play in an AVCHD player, which plays "
                                  "H.264 video with AC-3 or LPCM sound. Choose --blu-ray for it, or convert it.");
    }
    // The two lines of a 3D film in one track name its parts: subTrack=1 is the second view (MVC), subTrack=2 the first
    // (AVC). With the two numbers swapped, the H.264 line holds the second view, and no line counts as the first view.
    const auto param = [](const StreamInfo& si, const char* name)
    {
        const auto itr = si.m_addParams.find(name);
        return itr == si.m_addParams.end() ? std::string() : trimStr(itr->second);
    };
    const auto swappedPair = [&](const StreamInfo& avc, const StreamInfo& mvc)
    {
        return avc.m_codec == h264CodecInfo.programName && param(avc, "subTrack") == "1" &&
               mvc.m_codec == h264DepCodecInfo.programName && param(mvc, "subTrack") == "2" &&
               avc.m_streamName == mvc.m_streamName && param(avc, "track") == param(mvc, "track");
    };
    if (!avcFound && secondViewAsAvc && mvcFound)
        for (const StreamInfo& avc : ci)
            if (std::any_of(ci.begin(), ci.end(), [&](const StreamInfo& mvc) { return swappedPair(avc, mvc); }))
                THROW(ERR_INVALID_STREAMS_SELECTED,
                      "The two subTrack numbers of the 3D video are swapped: subTrack=1 is the second view (MVC) and "
                      "subTrack=2 the first view (AVC). Give the V_MPEG4/ISO/AVC line subTrack=2 and the "
                      "V_MPEG4/ISO/MVC line subTrack=1.")
    if (!avcFound && mvcFound)
        THROW(ERR_INVALID_STREAMS_SELECTED,
              "Fatal error: MVC depended view track can't be muxed without AVC base view track")
    if (!avcFound && secondViewAsAvc)
        THROW(ERR_INVALID_STREAMS_SELECTED,
              "The second view of 3D video (MVC) cannot be muxed alone: nothing can decode it without its first "
              "view. Add the track of the first view (AVC) of the same source.")
}

// A demux already puts a track's language and its delay into the file name. The same request asked
// for the chapters as well, and those cannot go in a file name, so they go in a text file beside
// the tracks.
//
// One time per line, hh:mm:ss.mmm. That is deliberately the form --custom-chapters accepts and the
// form the window's chapter box holds, so the file can be pasted straight back in and the marks
// rebuilt on a new disc without anyone retyping them.
//
// The list itself is not new: METADemuxer::getChapters() already walks a playlist's marks, adding
// each play item's own span as it goes, and falls back to the chapter list of a container such as
// Matroska. The mux path has used it for a while; nothing asked for it on a demux until now.
//
// A source with no chapters writes no file rather than an empty one, and a file that cannot be
// opened is a warning and not a failure: the tracks are the point of the run and they are already
// on disk by then.
// The chapters a source carries are times on the source's own timeline. A cut (--cut-start, --cut-end) keeps only a
// part of it, and the output begins at the cut start, so they were written where they no longer belong: a three-minute
// cut out of a film carried all 81 chapters of the film, at their old times. Only the chapters inside the cut are kept
// now, moved back by the cut start, and the chapter that is already playing where the cut starts opens the output at 0.
std::vector<AVChapter> MuxerManager::sourceChapters()
{
    if (!m_sourceChapters)
        m_sourceChapters = readSourceChapters();
    return *m_sourceChapters;
}

// --custom-chapters and --chapters-file are times on the source's timeline, as the source's own chapters are, and a cut
// moves them the same way: the window writes a disc's chapters from the source's as --custom-chapters. A disc moved
// them back by the cut start and dropped those before it, so it had no mark at its start; a Matroska output did not
// move them at all, and kept chapters past its end. Both now keep the chapters inside the cut, moved back, with the one
// playing at the cut start opening the output at 0.
void MuxerManager::moveChaptersByCut(std::vector<double>& times, std::vector<AVChapter>& info)
{
    m_givenChapters = times;
    m_givenChapterInfo = info;
    cutChapters(times, info);
}

// The chapters the muxer gets: those given, or the source's own with their names, which used to be dropped here
void MuxerManager::takeChapters()
{
    if (m_chapters.empty())
    {
        m_chapterInfo = sourceChapters();
        for (const auto& chapter : m_chapterInfo) m_chapters.push_back(static_cast<double>(chapter.start) / 1e9);
        return;
    }
    if (!m_chapterInfo.empty())
        return;
    // Times typed or edited without names (--custom-chapters) where the source names its chapters: a time that is one
    // of the source's keeps that chapter's name and language. Editing the window's list of a source's chapters, even to
    // add one, turned every name into "Chapter n".
    const std::vector<AVChapter> source = sourceChapters();
    std::vector<AVChapter> named(m_chapters.size());
    bool anyNamed = false;
    for (size_t i = 0; i < m_chapters.size(); ++i)
    {
        const auto at = llround(m_chapters[i] * 1e9);
        named[i].start = at;
        for (const auto& chapter : source)
            if (std::llabs(chapter.start - at) <= 1000000 && !chapter.cTitle.empty())
            {
                named[i] = chapter;
                named[i].start = at;
                // The end is where the edited list goes on, not where the source's chapter ended: 0;4;6;8 over chapters
                // 0-4, 4-8 and 8-10 gave 4-8 and a chapter at 6 inside it, and 0;8 a gap from 4 to 8. The last one
                // keeps its end only where it was the source's last, which ends with the title.
                named[i].end = -1;
                if (i + 1 < m_chapters.size())
                {
                    const auto next = llround(m_chapters[i + 1] * 1e9);
                    if (next > at)
                        named[i].end = next;
                }
                else if (std::none_of(source.begin(), source.end(),
                                      [&](const AVChapter& later) { return later.start > chapter.start; }))
                    named[i].end = chapter.end;
                anyNamed = true;
                break;
            }
    }
    if (anyNamed)
        m_chapterInfo = named;
}

// ** A CHAPTER MOVES WITH A PAUSE THAT IS CLOSED. ** Picture and sound go on without the pause they share, and the
// chapters after it kept their times: each came later than its picture by the length of the pause, on a disc, in a
// Matroska file and in the files of a demux, and a split at the chapters was made that much too late. A pause is known
// once the demuxer has read past it, mostly before the packets after it are muxed, so the muxer that splits is told in
// time (of a Matroska source with large pictures now and then some pictures later: the part for a chapter inside the
// pause begins at the next key picture then); the lists are written again at the end.
void MuxerManager::followPauses()
{
    const auto* mkv = dynamic_cast<const MatroskaMuxer*>(m_mainMuxer.get());
    const int64_t outputStart = mkv != nullptr ? mkv->outputStart() : INT64_MIN;
    if (m_pausesNoted == AbstractDemuxer::closedNoted() && m_outputStart == outputStart)
        return;
    m_pausesNoted = AbstractDemuxer::closedNoted();
    m_outputStart = outputStart;
    ClosedPauses pauses = closedPauses();
    if (pauses == m_pauses)
        return;
    m_pauses = std::move(pauses);
    m_sourceChapters = readSourceChapters();
    m_chapters = m_givenChapters;
    m_chapterInfo = m_givenChapterInfo;
    cutChapters(m_chapters, m_chapterInfo);
    m_placedChapters = m_chapters;
    takeChapters();
    if (!m_mainMuxer)
        return;
    std::vector<double> asGiven = m_placedAsGiven;
    if (m_givenChapters.empty())
    {
        const int64_t start =
            m_cutStart > 0 ? llround(static_cast<double>(m_cutStart) * 1e9 / static_cast<double>(INTERNAL_PTS_FREQ))
                           : 0;
        asGiven.clear();
        for (const AVChapter& chapter : m_chapterInfo)
            asGiven.push_back(static_cast<double>(chapter.given - start) / 1e9);
    }
    m_mainMuxer->placeChapters(m_chapters, asGiven, m_chapterInfo, m_pauses);
}

// The chapters without the pauses that are closed. Two that come to the same place by it, as those inside one pause do,
// are one: the later, which names what follows.
static void placeInPauses(const ClosedPauses& pauses, std::vector<AVChapter>& chapters, std::vector<double>* times)
{
    std::vector<int64_t> before;
    for (AVChapter& chapter : chapters)
    {
        before.push_back(chapter.start);
        chapter.given = chapter.start;
        chapter.start = pauses.placed(chapter.start);
        if (chapter.end >= 0)
            chapter.end = pauses.placed(chapter.end);
    }
    const auto near = [](const int64_t one, const int64_t other) { return std::llabs(one - other) < 1000000; };
    for (size_t i = chapters.size(); i-- > 1;)
        if (near(chapters[i].start, chapters[i - 1].start) && !near(before[i], before[i - 1]))
        {
            chapters.erase(chapters.begin() + static_cast<std::ptrdiff_t>(i - 1));
            if (times != nullptr)
                times->erase(times->begin() + static_cast<std::ptrdiff_t>(i - 1));
        }
}

void MuxerManager::cutChapters(std::vector<double>& times, std::vector<AVChapter>& info)
{
    m_chaptersPastEnd.clear();
    std::vector<double> given;  // as they were given, where a pause moves them
    if (!m_pauses.empty() && !times.empty())
    {
        given = times;
        std::vector<AVChapter> placed = info;
        placed.resize(times.size());
        for (size_t i = 0; i < times.size(); ++i) placed[i].start = llround(times[i] * 1e9);
        placeInPauses(m_pauses, placed, &times);
        m_placedAsGiven = times;
        for (size_t i = 0; i < times.size(); ++i) times[i] = static_cast<double>(placed[i].start) / 1e9;
        if (!info.empty())
            info = std::move(placed);
    }
    if (m_cutStart <= 0 && m_cutEnd <= 0)
        return;
    const double start = m_cutStart > 0 ? static_cast<double>(m_cutStart) / INTERNAL_PTS_FREQ : 0.0;
    const double end = m_cutEnd > 0 ? static_cast<double>(m_cutEnd) / INTERNAL_PTS_FREQ : 1e300;
    std::vector<int64_t> nano;
    if (!m_pauses.empty())
        for (const double time : times) nano.push_back(llround(time * 1e9));
    const int64_t startNano = llround(start * 1e9);
    const int64_t untilNano = m_pauses.playingUntil(startNano, nano);
    // (up to this chapter, one that a closed pause left a little after the start is the one playing there)
    const auto atOrBefore = [&](const size_t i)
    { return times[i] <= start || (untilNano > startNano && nano[i] <= untilNano); };
    std::vector<double> keptTimes;
    std::vector<double> keptAsGiven;  // the same ones where a pause moves them, before that
    std::vector<AVChapter> keptInfo;
    int playing = -1;
    // ** A CHAPTER AT OR AFTER THE END OF THE CUT IS SAID TO BE LEFT OUT. ** It was dropped without a word. One line
    // says so, for all of them: the window gives a disc all the chapters of its source.
    // ** ONLY WHERE THE OUTPUT HAS A LIST OF CHAPTERS. ** A transport stream was told so too, and writes no chapters:
    // the line is for a disc and a Matroska file.
    const bool listWritten = m_bluRayMode || dynamic_cast<MatroskaMuxerFactory*>(&m_factory) != nullptr;
    size_t pastEnd = 0;
    double firstPastEnd = 0.0;
    for (size_t i = 0; i < times.size(); ++i)
    {
        if (atOrBefore(i))
        {
            if (playing < 0 || times[i] > times[playing])
                playing = static_cast<int>(i);
        }
        else if (times[i] < end)
        {
            keptTimes.push_back(times[i] - start);
            if (!given.empty())
                keptAsGiven.push_back(m_placedAsGiven[i] - start);
            if (i < info.size())
            {
                AVChapter moved = info[i];
                moved.start = llround(keptTimes.back() * 1e9);
                moved.end = moved.end >= 0 ? moved.end - llround(start * 1e9) : -1;
                keptInfo.push_back(std::move(moved));
            }
        }
        else if (times[i] >= end && (pastEnd++ == 0 || times[i] < firstPastEnd))
            firstPastEnd = times[i];
    }
    // (its time as it was given, not as a pause moved it, and the number of those given: two inside one pause are one
    // now)
    if (pastEnd > 0 && !given.empty())
    {
        std::sort(given.begin(), given.end());
        const auto first =
            std::partition_point(given.begin(), given.end(), [&](const double time)
                                 { return static_cast<double>(m_pauses.placed(llround(time * 1e9))) / 1e9 < end; });
        if (first != given.end())
        {
            firstPastEnd = *first;
            pastEnd = static_cast<size_t>(given.end() - first);
        }
    }
    // Said at the end of the mux: a pause that is closed can bring one before the end of the cut
    if (listWritten && pastEnd == 1)
        m_chaptersPastEnd = "Warning: the chapter at " + floatToTime(firstPastEnd) +
                            " is at or after the end of the cut (" + floatToTime(end) + ") and is left out.";
    else if (listWritten && pastEnd > 1)
        m_chaptersPastEnd = "Warning: " + std::to_string(pastEnd) + " chapters, from the one at " +
                            floatToTime(firstPastEnd) + " on, are at or after the end of the cut (" + floatToTime(end) +
                            ") and are left out.";
    if (playing >= 0)
    {
        keptTimes.insert(keptTimes.begin(), 0.0);
        if (!given.empty())
            keptAsGiven.insert(keptAsGiven.begin(), 0.0);
        if (static_cast<size_t>(playing) < info.size())
        {
            AVChapter first = info[playing];
            first.start = 0;
            first.end = first.end > llround(start * 1e9) ? first.end - llround(start * 1e9) : -1;
            keptInfo.insert(keptInfo.begin(), std::move(first));
        }
    }
    times = keptTimes;
    m_placedAsGiven = std::move(keptAsGiven);
    if (!info.empty())
        info = keptInfo;
}

std::vector<AVChapter> MuxerManager::readSourceChapters()
{
    // Asked for an output without the source's chapters. Nothing else said so: with no chapter option at all the
    // source's own were taken over, so a Matroska output got them although the window's "No chapters" was chosen.
    if (m_noChapters)
        return {};
    // The files are opened for them, so they are read once and moved again for each pause
    if (!m_storedChapters)
        m_storedChapters = m_metaDemuxer.getChapters();
    std::vector<AVChapter> chapters = *m_storedChapters;
    if (!m_pauses.empty())
        placeInPauses(m_pauses, chapters, nullptr);
    if (m_cutStart <= 0 && m_cutEnd <= 0)
        return chapters;

    // The cut is in the internal clock; double, because the clock times 1e9 does not fit in 64 bits.
    const auto toNano = [](const int64_t pts)
    { return static_cast<int64_t>(static_cast<double>(pts) * 1e9 / static_cast<double>(INTERNAL_PTS_FREQ) + 0.5); };
    const int64_t startNano = m_cutStart > 0 ? toNano(m_cutStart) : 0;
    const int64_t endNano = m_cutEnd > 0 ? toNano(m_cutEnd) : std::numeric_limits<int64_t>::max();

    std::vector<int64_t> starts;
    for (const AVChapter& chapter : chapters) starts.push_back(chapter.start);
    const int64_t playingUntil = m_pauses.playingUntil(startNano, starts);
    std::vector<AVChapter> kept;
    const AVChapter* playing = nullptr;  // the last chapter that starts at or before the cut start
    for (const AVChapter& chapter : chapters)
    {
        if (chapter.start <= playingUntil)
        {
            if (!playing || chapter.start > playing->start)
                playing = &chapter;
        }
        else if (chapter.start < endNano)
        {
            AVChapter moved = chapter;
            moved.start -= startNano;
            if (moved.end >= 0)
                moved.end -= startNano;
            kept.push_back(std::move(moved));
        }
    }
    if (playing)
    {
        AVChapter first = *playing;
        first.start = 0;
        first.end = first.end > startNano ? first.end - startNano : -1;
        kept.insert(kept.begin(), std::move(first));
    }
    std::sort(kept.begin(), kept.end());
    return kept;
}

// The room a disc image keeps for its file system (its metadata area) is set aside before the mux and cannot grow
// later. Every part of a split adds to it: the clip, its clip information and the backup of that, three files, and
// in 3D the second view's clip, its two clip information files and the interleaved file as well. The default held
// about forty parts, and a split into more ran out of room only when the image was finished, after the whole mux:
// 79 parts of a disc feature cut every 2 seconds did. So the parts are reckoned before the mux where that can be done:
// the sources' size over the part size, the length of the cut (or the length the sources state) over the part length,
// or the number of chapters. The room grows only when the default would not hold them, so a split into a few parts
// gives the same image as before. A split that could not be reckoned still gets the plain refusal when the image is
// finished, which asks for --extra-iso-space, and that is added on top of the room worked out here. It replaced that
// room: the room of a split fell by the 4 blocks of its default, the message's own figure was too small, and a split
// counted from the length its source states was refused with --extra-iso-space=1 although it fit without the option.
int MuxerManager::getExtraISOBlocks()
{
    const int given = m_extraIsoBlocksGiven ? m_extraIsoSpace : 0;
    int64_t parts = 0;
    if (m_isoSplitBytes > 0)
        // A part is cut at the first key frame past the size, so none is smaller, and the transport stream adds
        // about 5 per cent to what the sources hold.
        parts = (std::max)(parts, sourceSize() / 100 * 106 / m_isoSplitBytes + 1);
    if (m_isoSplitTicks > 0)
    {
        const auto toNano = [](const int64_t pts)
        { return static_cast<int64_t>(static_cast<double>(pts) * 1e9 / static_cast<double>(INTERNAL_PTS_FREQ)); };
        const int64_t fromNano = m_cutStart > 0 ? toNano(m_cutStart) : 0;
        const int64_t toEndNano = m_cutEnd > 0 ? toNano(m_cutEnd) : m_metaDemuxer.statedDurationNano();
        const double partNano = static_cast<double>(m_isoSplitTicks) * 1e9 / static_cast<double>(INTERNAL_PTS_FREQ);
        if (toEndNano > fromNano)
            parts = (std::max)(
                parts, static_cast<int64_t>((std::min)(static_cast<double>(toEndNano - fromNano) / partNano, 1e9)) + 1);
    }
    if (m_isoSplitChapters)
    {
        const size_t marks = m_chapters.empty() ? sourceChapters().size() : m_chapters.size();
        parts = (std::max)(parts, static_cast<int64_t>(marks) + 1);
    }
    if (parts <= 1)
        return m_extraIsoBlocks + given;

    // About twenty sectors for what every disc has, and three a part in 2D, seven in 3D; counted with room to spare.
    constexpr int64_t SECTORS_PER_BLOCK = ALLOC_BLOCK_SIZE / SECTOR_SIZE;
    const int64_t needed = 64 + parts * (getMvcFound() ? 8 : 4);
    const int64_t room = IsoWriter::metadataBlocks(sourceSize(), m_extraIsoBlocks) * SECTORS_PER_BLOCK;
    if (needed <= room)
        return m_extraIsoBlocks + given;
    return m_extraIsoBlocks + static_cast<int>((needed - room + SECTORS_PER_BLOCK - 1) / SECTORS_PER_BLOCK) + given;
}

// again: at the end of the demux, once a pause was closed, over the files written before it; said once, before
void MuxerManager::writeChapterFile(const std::string& outDirName, const bool again)
{
    std::vector<AVChapter> chapters = sourceChapters();
    if (chapters.empty())
        return;
    // --cut-pictures=cover: the demuxed video begins at its key picture before the cut, and the chapters, times from
    // the cut, describe that video. The chapter playing at the cut stays at its start.
    const auto key = m_cutKeyFrom.find(m_cutMainVideo);
    const int64_t before = key != m_cutKeyFrom.end() ? cutKeyBefore(key->second) : 0;
    if (m_cutCover && m_cutStart > 0 && before > 0)
    {
        const auto shift =
            static_cast<int64_t>(static_cast<double>(before) * 1e9 / static_cast<double>(INTERNAL_PTS_FREQ) + 0.5);
        for (AVChapter& chapter : chapters)
        {
            if (chapter.start > 0)
                chapter.start += shift;
            if (chapter.end >= 0)
                chapter.end += shift;
        }
    }

    const std::string fileName = closeDirPath(toNativeSeparators(outDirName)) + "chapters.txt";
    const std::string shownName = shownOutputName(fileName);  // the demux may be written into a temporary folder
    TextFile file;
    if (!file.open(fileName.c_str(), File::ofWrite))
    {
        LTRACE(LT_WARN, 2, "Warning: can't write the chapter list to " << shownName);
        return;
    }
    for (const auto& chapter : chapters)
        if (!file.writeLine(floatToTime(static_cast<double>(chapter.start) / 1e9)))
        {
            LTRACE(LT_WARN, 2, "Warning: can't write the chapter list to " << shownName);
            file.close();
            return;
        }
    file.close();
    if (!again)
        LTRACE(LT_INFO, 2, "Chapters written to " << shownName << ", " << chapters.size() << " of them");

    // chapters.txt is deliberately left as it is: one bare time per line, because it is meant to be
    // pasted into the window's chapter box and because someone's script may be reading it. It has
    // no room for the names, so they go into a second file in the form other tools read back.
    const std::string xmlName = closeDirPath(toNativeSeparators(outDirName)) + "chapters.xml";
    if (writeChapterXml(xmlName, chapters))
    {
        if (!again)
            LTRACE(LT_INFO, 2, "Chapters with their names written to " << shownOutputName(xmlName));
    }
    else
        LTRACE(LT_WARN, 2, "Warning: can't write the chapter list to " << shownOutputName(xmlName));
}

// What a scan says of the dynamic range of a video track
static std::string dynamicRangeText(const MPEGStreamReader* const video)
{
    std::string text;
    const auto add = [&text](const std::string& name) { text += (text.empty() ? "" : ", ") + name; };
    uint8_t primaries = 2, transfer = 2, matrix = 2;
    if (!video->getColourDesc(primaries, transfer, matrix))
        transfer = 2;
    const auto* const hevc = dynamic_cast<const HEVCStreamReader*>(video);
    if (hevc != nullptr && hevc->hasHdr10())
        add("HDR10");
    else if (transfer == 16 && (hevc == nullptr || !hevc->holdsDvEnhancementLayer()))
        add("PQ");
    if (hevc != nullptr && hevc->hasHdr10plus())
        add("HDR10+");
    if (transfer == 18)
        add("HLG");
    if (hevc != nullptr && hevc->hasDvRpu())
    {
        const int layers = hevc->dvRpuElPresent();
        add(std::string("Dolby Vision") + (layers == 1                        ? " profile 7"
                                           : layers != 0                      ? ""
                                           : transfer == 16                   ? " profile 8.1"
                                           : transfer == 14 || transfer == 18 ? " profile 8.4"
                                           : transfer == 1                    ? " profile 8.2"
                                                                              : " profile 5"));
    }
    else if (hevc != nullptr && hevc->holdsDvEnhancementLayer())
        add("Dolby Vision enhancement layer");
    if (!text.empty())
        return text;
    return transfer == 2 ? "not marked as HDR" : "standard (SDR)";
}

// The bitrate a Blu-ray disc allows for the stream of all tracks, for each size of disc, or for the size given. An
// AVCHD or 3D disc, and a size whose rate is not known, have no line.
void MuxerManager::giveDiscRates(ScanChecks& checks) const
{
    if (!m_bluRayMode || m_avchdMode || m_demuxMode || dynamic_cast<MatroskaMuxerFactory*>(&m_factory) != nullptr)
        return;
    bool uhd = false;
    for (const StreamInfo& si : m_metaDemuxer.getStreamInfo())
    {
        if (si.m_isSubStream || si.m_codec == h264DepCodecInfo.programName)
            return;
        uhd |= si.m_codec == hevcCodecInfo.programName;
    }
    static constexpr int64_t GB = 1000000000;
    std::vector<std::pair<std::string, double>> rates;
    if (!uhd)
        rates.emplace_back("Blu-ray disc", 48.0e6);
    else
    {
        if (m_discSizeLimit <= 0 || (m_discSizeLimit > 26 * GB && m_discSizeLimit <= 51 * GB))
            rates.emplace_back("50 GB UHD disc", 81.7e6);
        if (m_discSizeLimit <= 0 || (m_discSizeLimit > 51 * GB && m_discSizeLimit <= 101 * GB))
            rates.emplace_back("66/100 GB UHD disc", 109.0e6);
    }
    checks.setDiscRates(rates);
}

ScanChecks::Source MuxerManager::pictureSource(const StreamInfo& si, const ScanChecks::Pictures& pictures) const
{
    ScanChecks::Source source;
    source.kept = dynamic_cast<const VideoCopyStreamReader*>(si.m_streamReader) != nullptr;
    source.cut = m_cutStart > 0 || m_cutEnd > 0;
    if (const auto* video = dynamic_cast<const MPEGStreamReader*>(si.m_streamReader))
    {
        source.fps = video->getFPS();
        source.pictures = video->streamReport().pictures();
        source.fields = video->streamReport().onFields();
    }
    if (const auto* container = dynamic_cast<const ContainerToReaderWrapper*>(si.m_dataReader))
    {
        const auto opened = container->m_demuxers.find(si.m_streamName);
        const int pid = SubTrackFilter::isSubTrack(si.m_pid) ? si.m_pid >> 16 : si.m_pid;
        if (opened != container->m_demuxers.end() && opened->second.m_demuxer != nullptr)
            if (const auto* kept = opened->second.m_demuxer->getSourceTimes(pid))
            {
                source.timed = !kept->times.empty();
                source.times = kept->times;
                source.playedTimes = kept->withoutClosed();
                source.tick = kept->tick;
                source.said = opened->second.m_demuxer->saidLengths(pid);
            }
    }
    source.shown = pictures.shown;
    source.from = pictures.from;
    source.to = pictures.to;
    return source;
}

// ** THE RATE OF THE SOURCE AND THAT OF THE OUTPUT. ** The output gives its pictures one rate. Where the pictures of
// the source last different lengths, or all of them another length, they are shown earlier or later than in the source,
// and the sound is not. Said once for each track, with the rates measured over the whole source; of a constant rate not
// where the job gives the rate (fps=) or changes the speed of the sound (stretch=).
void MuxerManager::warnFrameRate(const std::map<int, ScanChecks::Pictures>& pictures) const
{
    bool stretched = false;
    for (const StreamInfo& si : m_metaDemuxer.getStreamInfo()) stretched |= si.m_addParams.count("stretch") != 0;
    const auto speedGiven = [stretched](const StreamInfo& si) { return stretched || si.m_addParams.count("fps") != 0; };
    for (const StreamInfo& si : m_metaDemuxer.getStreamInfo())
    {
        const auto shown = pictures.find(si.m_streamReader->getStreamIndex());
        if (shown == pictures.end() || shown->second.shown.empty() || si.m_isSubStream ||
            SubTrackFilter::isSubTrack(si.m_pid) || shown->second.to < shown->second.from)
            continue;
        ScanChecks::Source source = pictureSource(si, shown->second);
        source.times = std::move(source.playedTimes);
        const std::string warning =
            ScanChecks::rateWarning(shown->first, source, shown->second.to - shown->second.from, speedGiven(si));
        if (!warning.empty())
            LTRACE(LT_WARN, 2, warning);
    }
}

const AbstractDemuxer::SourceTimes* MuxerManager::sourceTimes(const StreamInfo& si, std::vector<std::string>& files)
{
    files = {si.m_streamName};
    const auto* container = dynamic_cast<const ContainerToReaderWrapper*>(si.m_dataReader);
    if (container == nullptr)
        return nullptr;
    const auto opened = container->m_demuxers.find(si.m_streamName);
    if (opened == container->m_demuxers.end() || opened->second.m_demuxer == nullptr)
        return nullptr;
    if (const auto* join = dynamic_cast<const FileListIterator*>(opened->second.m_iterator);
        join != nullptr && !join->getFiles().empty())
        files = join->getFiles();
    return opened->second.m_demuxer->getSourceTimes(SubTrackFilter::isSubTrack(si.m_pid) ? si.m_pid >> 16 : si.m_pid);
}

// Whether timeshift= moves a track of the file this one is from
bool MuxerManager::isMoved(const StreamInfo& si)
{
    const auto* container = dynamic_cast<const ContainerToReaderWrapper*>(si.m_dataReader);
    if (container == nullptr)
        return false;
    const auto opened = container->m_demuxers.find(si.m_streamName);
    return opened != container->m_demuxers.end() &&
           (opened->second.m_pictureMoved != 0 || !opened->second.m_moved.empty());
}

// Whether a picture time is a damaged one: more than 5 s off the latest one, and the next is near that again
static bool isStray(const int64_t latest, const int64_t time, const int64_t next)
{
    constexpr int64_t NEAR = 5000000000;
    const auto near = [latest](const int64_t t) { return t >= latest - NEAR && t <= latest + NEAR; };
    return !near(time) && near(next);
}

// From the first picture shown of a file to the last one: added up over where its clock begins anew (as placesInFile)
static int64_t shownLength(const std::vector<int64_t>& times, const size_t begin, const size_t end)
{
    constexpr int64_t SECOND = 1000000000;
    int64_t first = times[begin];
    int64_t latest = first;
    int64_t last = first;
    int64_t moved = 0;
    for (size_t i = begin; i < end; ++i)
    {
        const int64_t time = times[i];
        if (i + 1 < end && isStray(latest, time, times[i + 1]))
            continue;
        if (time < latest - 5 * SECOND || time > latest + 60 * SECOND)
        {
            moved += latest - time;
            latest = time;
        }
        latest = (std::max)(latest, time);
        last = (std::max)(last, latest + moved);
        if (moved == 0)
            first = (std::min)(first, time);
    }
    return last - first;
}

// Where in the film of a file its pictures at the from of each of these pauses are shown, in ns from its first one: the
// pauses are in the order of their from, and the times of its pictures are times[begin] to times[end - 1], in decoding
// order. A clock that begins anew inside the file, as where two recordings were put together, goes on there.
std::vector<int64_t> MuxerManager::placesInFile(const AbstractDemuxer::SourceTimes& source, const size_t begin,
                                                const size_t end,
                                                const std::vector<AbstractDemuxer::SourceTimes::Closed>& pauses)
{
    constexpr int64_t SECOND = 1000000000;
    constexpr int64_t ROUNDING = AbstractDemuxer::SourceTimes::ROUNDING;
    std::vector<int64_t> places;
    for (const auto& pause : pauses) places.push_back(pause.from);
    int64_t first = source.times[begin];  // the earliest before the clock begins anew
    int64_t latest = first;
    int64_t moved = 0;
    for (size_t i = begin; i < end; ++i)
    {
        const int64_t time = source.times[i];
        if (i + 1 < end && isStray(latest, time, source.times[i + 1]))
            continue;
        if (time < latest - 5 * SECOND || time > latest + 60 * SECOND)
        {
            moved += latest - time;
            latest = time;
        }
        latest = (std::max)(latest, time);
        if (moved == 0)
            first = (std::min)(first, time);
        auto at = std::lower_bound(pauses.begin(), pauses.end(), time - ROUNDING,
                                   [](const AbstractDemuxer::SourceTimes::Closed& pause, const int64_t from)
                                   { return pause.from < from; });
        for (; at != pauses.end() && at->from <= time + ROUNDING; ++at)
            if (i < at->noted)
                places[static_cast<size_t>(at - pauses.begin())] = at->from + moved;
    }
    for (int64_t& place : places) place -= first;
    return places;
}

// ** A PAUSE THAT THE PICTURE KEPT IS NOT SAID AS CLOSED. ** A pause is noted as closed where the sound pauses with the
// source's picture times (AbstractDemuxer::noteClosed). Where pictures are missing there, a reader that places its
// pictures by their order count shows the next one at its own time: the sound alone closed the pause, the picture was
// no shorter, and the lines of reportClosedPause said that both were. Gives the pauses of a track that its picture in
// the output closed. shown: the times that the mux loop read for the pictures of the track, in the order read,
// neighbours at one time once, also those of pictures that a cut start leaves out. Each picture of the source is the
// one at its place among them, in the order they are shown. A pause is left out where the pictures around it are
// further apart in that list than in the source without it, by half of it or more. That cannot be told, and the pause
// counts as closed: where no picture of its file is in the list before it or none after it; for every pause of a file
// whose times, as far as they were read, hold one that lies more than 5 s under or more than 60 s over the highest
// before it (a clock that begins anew, one stray time, or a pause of more than 60 s); and for every pause of the track
// where the list, with a time that it holds twice counted once, has another number of times than the source has, but
// for the cut end below.
// A limit: the two distances are compared as they are. Where the output has another picture rate than the times of the
// source (fps=), they are on different clocks, and a pause can be judged wrongly.
// cutEnd: the output ends at a cut, so the list can be shorter than the times of the source. Where it then holds no
// time twice, its entries are taken for the first pictures of the source, as many as were read, and a pause after them
// counts as closed.
// Where the pictures of a track were not gathered (a demux without a report), reportClosedPause does not call this, and
// every noted pause counts as closed.
static std::vector<AbstractDemuxer::SourceTimes::Closed> closedInOutput(const AbstractDemuxer::SourceTimes& source,
                                                                        std::vector<int64_t> shown, const bool cutEnd)
{
    constexpr int64_t SECOND = 1000000000;
    constexpr int64_t NEW_FILE = AbstractDemuxer::SourceTimes::NEW_FILE;
    constexpr int64_t ROUNDING = AbstractDemuxer::SourceTimes::ROUNDING;
    const size_t all = shown.size();
    std::sort(shown.begin(), shown.end());
    shown.erase(std::unique(shown.begin(), shown.end()), shown.end());
    const auto files = static_cast<size_t>(std::count(source.times.begin(), source.times.end(), NEW_FILE));
    const bool firstOnly = cutEnd && shown.size() == all && shown.size() + files < source.times.size();
    if (shown.size() + files != source.times.size() && !firstOnly)
        return source.closed;
    const std::vector<int64_t> played = source.withoutClosed();
    std::vector<AbstractDemuxer::SourceTimes::Closed> result;
    std::vector<std::pair<int64_t, int64_t>> inOrder;  // the pictures of a file as they are shown: (time, played)
    size_t before = 0;                                 // the pictures of the files before it
    for (size_t begin = 0; begin < source.times.size();)
    {
        const auto isEnd =
            std::find(source.times.begin() + static_cast<std::ptrdiff_t>(begin), source.times.end(), NEW_FILE);
        const auto end = static_cast<size_t>(isEnd - source.times.begin());
        // (the pictures of this file that the output has: all of them, but for a cut end)
        const size_t read = (std::min)(end - begin, shown.size() - (std::min)(before, shown.size()));
        inOrder.clear();
        bool oneClock = true;
        int64_t latest = source.times[begin];
        for (size_t i = begin; i < begin + read; ++i)
        {
            const int64_t time = source.times[i];
            oneClock = oneClock && time >= latest - 5 * SECOND && time <= latest + 60 * SECOND;
            latest = (std::max)(latest, time);
            inOrder.emplace_back(time, played[i]);
        }
        std::sort(inOrder.begin(), inOrder.end());
        const auto placeOf = [&inOrder](const int64_t time)
        {
            const auto place = std::lower_bound(inOrder.begin(), inOrder.end(), std::pair{time, INT64_MIN});
            return static_cast<size_t>(place - inOrder.begin());
        };
        for (const auto& pause : source.closed)
        {
            if (pause.noted < begin || pause.noted > end)
                continue;
            // the first picture shown after it, and the last one shown before it
            const size_t after = placeOf(pause.to - ROUNDING);
            const size_t last = (std::min)(placeOf(pause.from + ROUNDING + 1), after);
            bool kept = false;
            if (oneClock && last > 0 && after < inOrder.size())
            {
                const int64_t inSource = inOrder[after].second - inOrder[last - 1].second;
                const int64_t inOutput =
                    std::llround(static_cast<double>(shown[before + after] - shown[before + last - 1]) * 1e9 /
                                 static_cast<double>(INTERNAL_PTS_FREQ));
                kept = 2 * (inOutput - inSource) >= pause.length;
            }
            if (!kept)
                result.push_back(pause);
        }
        before += end - begin;
        begin = end + 1;
    }
    return result;
}

// ** SUBTITLES KEEP THEIR TIMES WHERE A PAUSE IS CLOSED. ** The picture and the sound go on without the pause they
// share, and the subtitles after it come later by its length, after one before the start of a cut as well. Said once,
// at the first pause before the end of what is muxed, where the subtitles are from a file the picture or the sound is
// from. Without such subtitles nothing is out of step: one line says that the output is shorter.
void MuxerManager::reportClosedPause(const std::map<int, ScanChecks::Pictures>& pictures) const
{
    std::set<std::string> read;
    for (const StreamInfo& si : m_metaDemuxer.getStreamInfo())
        if (!si.m_codec.empty() && (si.m_codec[0] == 'V' || si.m_codec[0] == 'A'))
            read.insert(si.m_streamName);
    const auto isRead = [&read](const std::string& name)
    {
        if (read.count(name) > 0)
            return true;
        const std::filesystem::path path(filesystemName(unquoteStr(name)));
        return std::any_of(read.begin(), read.end(),
                           [&path](const std::string& other)
                           {
                               std::error_code ec;
                               const std::filesystem::path otherPath(filesystemName(unquoteStr(other)));
                               return std::filesystem::equivalent(path, otherPath, ec) && !ec;
                           });
    };
    const std::vector<StreamInfo>& tracks = m_metaDemuxer.getStreamInfo();
    const bool subtitles = std::any_of(
        tracks.begin(), tracks.end(), [&](const StreamInfo& si)
        { return !si.m_codec.empty() && si.m_codec[0] == 'S' && si.m_pid != 0 && isRead(si.m_streamName); });
    constexpr int64_t NEW_FILE = AbstractDemuxer::SourceTimes::NEW_FILE;
    const auto ns = [](const int64_t time)
    { return std::llround(static_cast<double>(time) * 1e9 / static_cast<double>(INTERNAL_PTS_FREQ)); };
    for (const StreamInfo& si : tracks)
    {
        std::vector<std::string> files;  // those of the join or the playlist
        const auto* noted = sourceTimes(si, files);
        if (noted == nullptr || noted->closed.empty())
            continue;
        // (only the pauses that the picture closed too: closedInOutput)
        AbstractDemuxer::SourceTimes closedOnly = *noted;
        if (const auto shown = pictures.find(si.m_streamReader->getStreamIndex()); shown != pictures.end())
            closedOnly.closed = closedInOutput(*noted, shown->second.shown, m_cutEnd > 0);
        const AbstractDemuxer::SourceTimes* source = &closedOnly;
        if (source->closed.empty())
            continue;
        const std::vector<int64_t> played = source->withoutClosed();
        // how long the first file goes on before its first picture; with timeshift= the pauses are told from that
        // picture
        const int64_t before = isMoved(si) ? 0 : startsAfter(si);
        int64_t laid = shownFrom(si);  // where the first picture of the file of a join is
        size_t file = 0;
        std::string shorter;  // what is said of the first pause inside the output
        size_t inOutput = 0;  // how many of them there are
        for (size_t begin = 0; begin < source->times.size(); ++file)
        {
            const auto isEnd =
                std::find(source->times.begin() + static_cast<std::ptrdiff_t>(begin), source->times.end(), NEW_FILE);
            const auto end = static_cast<size_t>(isEnd - source->times.begin());
            if (end > begin)
            {
                // the first pause of this file: those after it are shown later
                std::vector<AbstractDemuxer::SourceTimes::Closed> pauses;
                for (const auto& pause : source->closed)
                    if (pause.noted >= begin && pause.noted <= end)
                        pauses.push_back(pause);
                std::stable_sort(pauses.begin(), pauses.end(),
                                 [](const auto& one, const auto& other) { return one.from < other.from; });
                const std::vector<int64_t> places =
                    pauses.empty() ? std::vector<int64_t>{} : placesInFile(*source, begin, end, pauses);
                const auto nameOf = [&]
                {
                    const size_t part = file < source->files.size() ? source->files[file] : 0;
                    return unquoteStr(part < files.size() ? files[part] : si.m_streamName);
                };
                if (!subtitles && !source->said)
                {
                    std::vector<std::pair<int64_t, int64_t>> inOrder;  // where each begins, and its length
                    for (size_t i = 0; i < places.size(); ++i) inOrder.emplace_back(places[i], pauses[i].length);
                    std::sort(inOrder.begin(), inOrder.end());
                    int64_t closed = 0;
                    for (const auto& [place, length] : inOrder)
                    {
                        const int64_t shown = laid + place - closed;
                        closed += length;
                        if (shown < ns(m_cutStart) || (m_cutEnd > 0 && shown >= ns(m_cutEnd)))
                            continue;
                        if (++inOutput == 1)
                            shorter = nameOf() + ": a pause of " + std::to_string((length + 500000) / 1000000) +
                                      " ms at " +
                                      floatToTime(static_cast<double>(place + (file == 0 ? before : 0)) / 1e9) +
                                      " in picture and sound was closed; the output is shorter by that much";
                    }
                }
                const auto earliest = std::min_element(places.begin(), places.end());
                if (subtitles && earliest != places.end() && (m_cutEnd <= 0 || laid + *earliest < ns(m_cutEnd)))
                {
                    const auto& found = pauses[static_cast<size_t>(earliest - places.begin())];
                    LTRACE(LT_WARN, 2,
                           "Warning: " << nameOf() << ": the pause of " << (found.length + 500000) / 1000000
                                       << " ms at "
                                       << floatToTime(static_cast<double>(*earliest + (file == 0 ? before : 0)) / 1e9)
                                       << " is closed. The subtitles after it come later than the picture by that "
                                          "much, and by each further pause that is closed.");
                    return;
                }
                laid += shownLength(played, begin, end);
            }
            begin = end + 1;
        }
        if (inOutput > 0)
        {
            LTRACE(LT_INFO, 2, shorter << (inOutput > 1 ? ", and by each further pause that is closed." : "."));
            return;
        }
    }
}

// The source times of the picture, or of the first track that has some
const AbstractDemuxer::SourceTimes* MuxerManager::pausedSource(const StreamInfo*& track) const
{
    std::vector<std::string> files;
    for (const StreamInfo& si : m_metaDemuxer.getStreamInfo())
        if (const auto* source = sourceTimes(si, files))
        {
            track = &si;
            return source;
        }
    return nullptr;
}

// Where the first picture of a track is on the timeline of the cut, in ns
int64_t MuxerManager::shownFrom(const StreamInfo& track) const
{
    const auto from = m_shownFrom.find(track.m_streamReader->getStreamIndex());
    if (from == m_shownFrom.end())
        return 0;
    return std::llround(static_cast<double>(from->second) * 1e9 / static_cast<double>(INTERNAL_PTS_FREQ));
}

// How long after the first picture or sound of its file it begins, in ns. The timeline of the cut begins with the first
// picture, but the times of a file and its chapters with whatever comes first: a recording often begins with its sound.
int64_t MuxerManager::startsAfter(const StreamInfo& track) const
{
    const auto from = m_shownFrom.find(track.m_streamReader->getStreamIndex());
    if (from == m_shownFrom.end())
        return 0;
    int64_t first = from->second;
    for (const StreamInfo& si : m_metaDemuxer.getStreamInfo())
        if (const auto shown = m_shownFrom.find(si.m_streamReader->getStreamIndex());
            shown != m_shownFrom.end() && si.m_streamName == track.m_streamName && !si.m_codec.empty() &&
            si.m_codec[0] != 'S')
            first = (std::min)(first, shown->second);
    return std::llround(static_cast<double>(from->second - first) * 1e9 / static_cast<double>(INTERNAL_PTS_FREQ));
}

// Where its first picture is on the timeline the chapters are placed on, in ns: that of the cut after a --cut-start; a
// disc and the parts of a transport stream count from their first picture, a Matroska file from its first packet
int64_t MuxerManager::chaptersFrom(const StreamInfo& track) const
{
    if (m_cutStart > 0)
        return shownFrom(track);
    if (dynamic_cast<TSMuxerFactory*>(&m_factory) != nullptr)
        return 0;
    if (const auto from = m_shownFrom.find(track.m_streamReader->getStreamIndex());
        m_outputStart != INT64_MIN && from != m_shownFrom.end())
        return std::llround(static_cast<double>(from->second - m_outputStart) * 1e9 /
                            static_cast<double>(INTERNAL_PTS_FREQ));
    return startsAfter(track);
}

// The pauses closed in the file the picture is from, on the timeline of its files one after the other, as the times of
// the chapters are.
ClosedPauses MuxerManager::closedPauses() const
{
    ClosedPauses result;
    const StreamInfo* track = nullptr;
    const AbstractDemuxer::SourceTimes* source = pausedSource(track);
    if (source == nullptr || source->closed.empty())
        return result;
    const std::vector<int64_t> played = source->withoutClosed();
    int64_t laid = chaptersFrom(*track);  // where the first picture of the file of a join is
    int64_t picture = INT64_MAX;          // how long one is shown, in the file with the shortest ones
    for (size_t begin = 0; begin < source->times.size();)
    {
        const auto at = [](const std::vector<int64_t>& times, const size_t i)
        { return times.begin() + static_cast<std::ptrdiff_t>(i); };
        const auto end = static_cast<size_t>(
            std::find(at(source->times, begin), source->times.end(), AbstractDemuxer::SourceTimes::NEW_FILE) -
            source->times.begin());
        std::vector<AbstractDemuxer::SourceTimes::Closed> pauses;
        for (const auto& pause : source->closed)
            if (end > begin && pause.noted >= begin && pause.noted <= end)
                pauses.push_back(pause);
        std::stable_sort(pauses.begin(), pauses.end(),
                         [](const auto& one, const auto& other) { return one.from < other.from; });
        const std::vector<int64_t> places =
            pauses.empty() ? std::vector<int64_t>{} : placesInFile(*source, begin, end, pauses);
        std::vector<std::pair<int64_t, int64_t>> inOrder;  // where each ends, and its length
        for (size_t i = 0; i < places.size(); ++i)
            inOrder.emplace_back(laid + places[i] + pauses[i].to - pauses[i].from, pauses[i].length);
        std::sort(inOrder.begin(), inOrder.end());
        for (const auto& [to, length] : inOrder) result.add(to, length);
        if (end > begin)
        {
            const int64_t shown = shownLength(played, begin, end);
            const int64_t each = end - begin > 1 ? shown / static_cast<int64_t>(end - begin - 1) : 0;
            laid += shown + each;
            if (each > 0)
                picture = (std::min)(picture, each);
            for (const auto& pause : pauses) laid += pause.length;
        }
        begin = end + 1;
    }
    if (picture != INT64_MAX)
        result.setPicture(picture);
    return result;
}

void MuxerManager::finishScanChecks(ScanChecks& checks, std::map<int, ScanChecks::Pictures>& pictures) const
{
    giveDiscRates(checks);
    for (const StreamInfo& si : m_metaDemuxer.getStreamInfo())
    {
        if (si.m_codec.empty() || si.m_codec[0] != 'V')
            continue;
        const int trackNo = si.m_streamReader->getStreamIndex();
        if (const auto* video = dynamic_cast<const MPEGStreamReader*>(si.m_streamReader))
            checks.addLine(trackNo, ScanChecks::DYNAMIC_RANGE, dynamicRangeText(video));
        checks.setSource(trackNo, pictureSource(si, pictures[trackNo]));
    }
    if (!m_demuxMode)
        checks.setChapters(m_chapters);
}

void MuxerManager::doMux(const string& outFileName, FileFactory* fileFactory)
{
    m_metaDemuxer.setCutEnd(m_cutEnd);
    // Run the discovery phase: probe all tracks to collect metadata
    // (channels, sample rate, resolution, codec-private, etc.) before
    // the main mux pipeline starts.  This is self-contained -- all
    // temporary I/O is closed before discoverStreams() returns.
    if (!m_discovered)
        m_discoveryData = m_metaDemuxer.discoverStreams();
    m_discovered = true;

    if (!m_demuxMode)
        m_metaDemuxer.settleRates();
    preinitMux(outFileName, fileFactory);

    // cover at a --cut-end: on a Blu-ray or AVCHD disc only, whose playlist stops playing at the cut (OUT_time). In a
    // file the pictures kept past the cut are shown, after a hole in the display order where the left out ones were.
    const bool coverEnd = m_cutCover && m_bluRayMode;
    // cover: the main video is known before the mux (findCutKeyPictures, the end of a --cut-end); inside: at its first
    // packet, as before
    if (m_cutCover && (m_cutStart > 0 || (coverEnd && m_cutEnd > 0)))
        findCutLayers(m_metaDemuxer.getStreamInfo());
    if (m_cutStart > 0)
        for (const StreamInfo& si : m_metaDemuxer.getStreamInfo())
            if (auto* copied = dynamic_cast<VideoCopyStreamReader*>(si.m_streamReader))
                copied->configUntilCutStart();
    // ** A JOIN IS NOT ITS FIRST FILE EITHER. ** The demux of "a.flac"+"b.flac" wrote the STREAMINFO of a.flac: the
    // samples and the MD5 of the first file alone, so the file was read as 5 s long where it holds 8 s, and a checking
    // decoder found the MD5 wrong. A FLAC track whose line joins files is written as a cut is
    // (FLACStreamReader::setPartOnly): its samples unknown and its MD5 not computed.
    // The reader is told of the join as well (FLACStreamReader::setJoined): where the first file ends with a short
    // frame, the joined stream is not of one block size.
    if (m_demuxMode)
        for (const StreamInfo& si : m_metaDemuxer.getStreamInfo())
            if (auto* flac = dynamic_cast<FLACStreamReader*>(si.m_streamReader))
            {
                if (m_cutStart > 0 || m_cutEnd > 0 || extractFileList(si.m_fullStreamName).size() > 1)
                    flac->setPartOnly();
                if (extractFileList(si.m_fullStreamName).size() > 1)
                    flac->setJoined();
            }
    findCutKeyPictures();
    applyCutOrigin();

    if (m_demuxMode)
        writeChapterFile(outFileName);

    m_fileWriter = std::make_unique<BufferedFileWriter>();
    MediaPacket avPacket;
    bool anyMuxed = false;
    bool anyAfterCutStart = false;      // a packet of the sources at or after --cut-start, kept or not
    std::set<int> endedByCut;           // streams that have reached --cut-end
    std::set<int> withPackets;          // streams that have given a packet, subtitles left out (--cut-end)
    std::map<int, int64_t> firstMuxed;  // the time of each stream's first packet muxed (the demux of a --cut-start)
    int64_t mainVideoDts = -1;          // the decoding time of the main video's last packet (--cut-end)
    std::set<int> shownBeforeEnd;       // the video streams that have given a picture shown before --cut-end
    // --cut-end and a made Dolby Vision layer (below): for each video stream the track it is the made layer of (or
    // -1), and for each such track the times of its pictures that are kept around the cut
    std::map<int, int> trackOfLayer;
    std::map<int, int> layerOfTrack;
    std::map<int, int> askedForLayer;
    std::map<int, std::set<int64_t>> keptAround;
    std::set<int> mutedByCut;            // --cut-start: the video streams that gave pictures, none of them kept
    std::map<int, int64_t> lastPicture;  // --cut-start: per video stream, the time of its last picture, and
    std::map<int, int64_t> lastKey;      // of its last key picture
    // The times of the video muxed, and of each subtitle track of a .sup file, of text or ASS drawn into pictures or of
    // an .idx/.sub pair (warnSubtitlesOutsideVideo); an .idx/.sub pair copied as it is, into a Matroska output, has a
    // subtitle in each packet
    int64_t videoFrom = -1;
    int64_t videoTo = -1;
    std::map<int, std::vector<int64_t>> subtitleTimes;
    std::set<int> subtitleUnits;
    for (const StreamInfo& si : m_metaDemuxer.getStreamInfo())
    {
        const bool copied = dynamic_cast<const MatroskaCopyStreamReader*>(si.m_streamReader) != nullptr;
        const auto* container = dynamic_cast<const ContainerToReaderWrapper*>(si.m_dataReader);
        const bool drawnAss = container != nullptr && container->m_assDrawing.count({si.m_streamName, si.m_pid}) > 0;
        const bool vobSubPair = si.m_pid > 0 && isVobSubPair(unquoteStr(trimStr(si.m_streamName)));
        if (si.m_codec == "S_HDMV/PGS" && copied && vobSubPair)
            subtitleUnits.insert(si.m_streamReader->getStreamIndex());
        if ((si.m_codec == "S_HDMV/PGS" && (si.m_pid == 0 || drawnAss || vobSubPair)) ||
            (si.m_codec == "S_TEXT/UTF8" && !copied))
            subtitleTimes[si.m_streamReader->getStreamIndex()];
    }
    // A picture a cut leaves out is not counted in the reader's "Processed N video frames", which counted every
    // picture of the source: part 2 of a film cut in two said 15000 for its 7488
    const auto leftOut = [](const MediaPacket& packet)
    {
        if (auto* video = dynamic_cast<MPEGStreamReader*>(packet.producer); video != nullptr && packet.payloadSize > 0)
            video->frameLeftOut();
        // A copied track the cut leaves empty counted the blocks read, and had no word that it is empty
        // (reportEmptyTracks)
        if (auto* copied = dynamic_cast<MatroskaCopyStreamReader*>(packet.producer);
            copied != nullptr && packet.payloadSize > 0)
            copied->frameLeftOut(packet);
        // A record of an SRT demux gives its number back: numbered when it was read, the first one written after a cut
        // was numbered 2 or 3, without the byte order mark of the file
        METADemuxer::packetLeftOut(packet);
    };

    // ** A DISPLAY SET OF SUBTITLES IS CUT WHOLE, BY THE TIME OF ITS COMPOSITION. ** The palette, the picture and the
    // end of a set are decoded before the time it is shown, up to about 70 ms, and each segment was left out by its own
    // time: a --cut-start between them wrote the composition without its picture, and the subtitle was not shown. As in
    // the parts of a playlist (TSDemuxer::keptInPart). A segment before the first composition goes by its own time.
    struct DisplaySet
    {
        bool open = false;
        int64_t shown = 0;
    };
    std::map<int, DisplaySet> displaySets;
    const auto shownTime = [&](const MediaPacket& packet)
    {
        if (packet.codecNumber != CODEC_S_PGS)
            return packet.presentTime;
        DisplaySet& set = displaySets[packet.trackNo];
        // (a segment drawn for a demux has its "PG" header and two times in front of it; only the first piece of a
        // segment handed on in pieces starts one)
        int segment = -1;
        if (packet.payload != nullptr && packet.payloadSize > 0 && (packet.packetFlags & MediaPacket::FORCE_NEW_FRAME))
            segment =
                packet
                    .payload[packet.payloadSize > 10 && packet.payload[0] == 'P' && packet.payload[1] == 'G' ? 10 : 0];
        if (segment == 0x16)  // the composition
            set = {true, packet.presentTime};
        const int64_t shown = set.open ? set.shown : packet.presentTime;
        if (segment == 0x80)  // the end of the set
            set.open = false;
        return shown;
    };

    // Only this loop looks at the signal: a signal before or after it ends the program as before (main). It stops
    // watching where it ends, not where the mux does: a request that came while the output was being finished was
    // taken, nobody looked at it any more, and the job ran on to its end.
    struct StopWatch
    {
        StopWatch() { setStopWatched(true); }
        ~StopWatch() { setStopWatched(false); }
        StopWatch(const StopWatch&) = delete;
        StopWatch& operator=(const StopWatch&) = delete;
    };
    auto stopWatch = std::make_unique<StopWatch>();
    // --scan: the checks of the tracks (scanChecks.h)
    std::unique_ptr<ScanChecks> checks;
    // the pictures of each video track, also of a mux (warnFrameRate)
    std::map<int, ScanChecks::Pictures> pictures;
    StreamReport::counts = StreamReport::wanted || !m_demuxMode;
    if (StreamReport::counts)
        for (const StreamInfo& si : m_metaDemuxer.getStreamInfo())
            if (!si.m_codec.empty() && si.m_codec[0] == 'V')
                pictures[si.m_streamReader->getStreamIndex()];
    if (StreamReport::wanted)
    {
        checks = std::make_unique<ScanChecks>();
        for (const StreamInfo& si : m_metaDemuxer.getStreamInfo())
            if (const char kind = si.m_codec.empty() ? ' ' : si.m_codec[0]; kind == 'V' || kind == 'A' || kind == 'S')
                checks->addTrack(si.m_streamReader->getStreamIndex(), kind == 'V'   ? ScanChecks::Kind::Video
                                                                      : kind == 'A' ? ScanChecks::Kind::Audio
                                                                                    : ScanChecks::Kind::Subtitles);
    }
    while (true)
    {
        // Ctrl+C or SIGTERM ended the program where it stood, and the part written so far stayed under the name of
        // the output with no word. It now ends as a failed job does: the unfinished output is removed and said so.
        if (const int sig = stopSignal(); sig != 0)
            THROW(ERR_COMMON, "The job was stopped by " << stopSignalName(sig) << " before it was finished.")
        const int avRez = m_metaDemuxer.readPacket(avPacket);

        if (avRez == BufferedReader::DATA_EOF)
            break;
        // (also those a cut leaves out)
        if (const auto shown = pictures.find(avPacket.trackNo);
            shown != pictures.end() && avPacket.payloadSize > 0 &&
            (shown->second.shown.empty() || shown->second.shown.back() != avPacket.presentTime))
            shown->second.shown.push_back(avPacket.presentTime);
        if (avPacket.payloadSize > 0)
        {
            const auto [from, isNew] = m_shownFrom.try_emplace(avPacket.trackNo, avPacket.presentTime);
            // a track that begins, or a picture shown before the first: the chapters are placed anew (followPauses)
            if (isNew || avPacket.presentTime < from->second)
                m_pausesNoted = 0;
            from->second = (std::min)(from->second, avPacket.presentTime);
        }
        const int64_t shownAt = m_cutStart > 0 || m_cutEnd > 0 ? shownTime(avPacket) : avPacket.presentTime;
        if (m_cutStart > 0)
        {
            if (avPacket.presentTime >= m_cutStart)
                anyAfterCutStart = true;
            // A video stream begins at its key picture at or before the cut (findCutKeyPictures), the rest at the cut
            const auto key = m_cutKeyFrom.find(avPacket.trackNo);
            int64_t from = key != m_cutKeyFrom.end() ? key->second : m_cutFromZero ? 0 : m_cutStart;
            // A Matroska file keeps its times in whole milliseconds, and the picture times are worked out from the
            // frame rate, so a key picture at 2043.708 ms is stored, listed and given as 2044 ms. A cut at that time
            // was taken to be after the picture, and the video began at the next key picture, 2 s later, with
            // --cut-pictures=inside and in 2.20.0 (measured: 382 pictures for 431). A picture of the video that is
            // less than half a millisecond before the cut is at it.
            if (key == m_cutKeyFrom.end() && isCutVideo(avPacket.producer))
                from -= INTERNAL_PTS_FREQ / 2000;
            if (isCutVideo(avPacket.producer))
            {
                lastPicture[avPacket.trackNo] = (std::max)(lastPicture[avPacket.trackNo], avPacket.presentTime);
                if (avPacket.packetFlags & MediaPacket::IS_IFRAME)
                    lastKey[avPacket.trackNo] = avPacket.presentTime;
                if (firstMuxed.count(avPacket.trackNo) == 0)
                    mutedByCut.insert(avPacket.trackNo);
            }
            // A WebVTT cue of an MP4 kept as text that starts before the cut and runs past it starts at the cut. Every
            // other subtitle before the cut is left out.
            if (avPacket.codecNumber == CODEC_S_MKVCOPY && avPacket.presentTime < from &&
                avPacket.presentTime + avPacket.shownDuration > from)
                if (auto* copy = dynamic_cast<MatroskaCopyStreamReader*>(avPacket.producer); copy && copy->endsAtCut())
                    copy->reshapeLast(avPacket, from, avPacket.presentTime + avPacket.shownDuration - from);
            if ((avPacket.codecNumber == CODEC_S_PGS ? shownAt : avPacket.presentTime) < from ||
                !keptAfterCutStart(avPacket))
            {
                leftOut(avPacket);
                continue;
            }
            mutedByCut.erase(avPacket.trackNo);
        }
        if (m_cutEnd > 0)
        {
            // A subtitle packet past the cut is dropped, but it does not end the cut. Its timestamp
            // can run more than a second ahead of the pictures still being read, so stopping at it
            // cut the video and audio short: 213 pictures of a 10 second cut instead of 240.
            const bool subtitle = avPacket.codecNumber == CODEC_S_PGS || avPacket.codecNumber == CODEC_S_SRT ||
                                  avPacket.codecNumber == CODEC_S_SUP || avPacket.codecNumber == CODEC_S_MKVCOPY;
            // A WebVTT cue of an MP4 kept as text that starts before the cut and runs past it ends at the cut. Every
            // other subtitle keeps its own duration.
            if (avPacket.codecNumber == CODEC_S_MKVCOPY && avPacket.presentTime < m_cutEnd &&
                avPacket.presentTime + avPacket.shownDuration > m_cutEnd)
                if (auto* copy = dynamic_cast<MatroskaCopyStreamReader*>(avPacket.producer); copy && copy->endsAtCut())
                    copy->reshapeLast(avPacket, avPacket.presentTime, m_cutEnd - avPacket.presentTime);
            // A stream ends at its first packet that is shown at or after the cut: a B picture that follows
            // such a picture refers to it and cannot be kept without it. The mux used to end for every stream
            // at that first packet of ANY stream. Video comes in decoding order, so the picture of another
            // stream decoded at nearly the same time was lost: the two layers of a Dolby Vision disc ended
            // with different pictures, and the last audio before the cut was lost as well.
            //
            // The mux ends when every stream that has given a packet has ended. The packets come nearly,
            // not exactly, in the order of their decoding times: the mux used to end at the first packet
            // decoded at or after the cut, and the sound read a little later than the pictures lost its
            // last frames before the cut, 2 AC-3 frames (64 ms) at a cut on an I picture. A stream that gives nothing
            // more ends the mux 2 s of decoding time past the cut, as nothing of it can be that late.
            //
            // --cut-pictures=cover: a video stream ends at its first picture DECODED at or after the cut. The B
            // pictures shown just before the cut are made from a picture shown at or after it, which is decoded before
            // them; it was left out, and they with it, so the pictures of up to a group were in neither part of a film
            // cut in two. A disc does not show what is kept past the cut (OUT_time, m_cutShownTo), and only a disc
            // ends so (coverEnd): any other output ends as with inside.
            // A video that shows nothing before the cut (it begins after it) ends as before, at its first picture shown
            // at or after the cut: nothing it shows needs that picture.
            if (!subtitle)
                withPackets.insert(avPacket.trackNo);
            const bool video = isCutVideo(avPacket.producer);
            if (video && avPacket.presentTime < m_cutEnd && endedByCut.count(avPacket.trackNo) == 0)
                shownBeforeEnd.insert(avPacket.trackNo);
            const bool endByDecoding = coverEnd && video && shownBeforeEnd.count(avPacket.trackNo) != 0;
            // ** A MADE DOLBY VISION LAYER ENDS WITH THE PICTURES OF ITS TRACK. ** The second layer that is made for
            // a single layer track is a stream of key pictures, one for each picture of the track. It ended by the
            // rule of any stream, at the cut, while the track ends by what its pictures are made from: with cover it
            // keeps the pictures decoded before the cut and shown after it, and those had no picture of the layer,
            // so a player's second decoder had nothing for them at the end of the clip; with inside it leaves out
            // the last pictures before the cut, and the layer had pictures the track did not. The layer now keeps
            // what the track keeps: around the cut, the picture of each time the track kept a picture of. A picture
            // of the layer needs no other, so the ones between are left out. The pictures of the track come first:
            // a picture of the track is decoded before the layer's picture of that time. The layer has ended when
            // the track has, and a picture of the layer is later than the last one the track kept.
            bool noPictureOfTheTrack = false;
            int track = -1;  // the track this stream is the made layer of
            if (video)
            {
                auto known = trackOfLayer.find(avPacket.trackNo);
                if (known == trackOfLayer.end())
                {
                    known =
                        trackOfLayer.emplace(avPacket.trackNo, m_metaDemuxer.trackOfMadeLayer(avPacket.trackNo)).first;
                    if (known->second >= 0)
                        keptAround[known->second];
                }
                track = known->second;
                // The layer of a track is handed on some pictures after the track (its pictures are put in the order
                // they are shown in first), so at a cut near the start it has given no packet when the track ends:
                // the mux ended there, and the layer was empty. It is waited for from the first packet of its track.
                // (asked again for the first packets of a track: whether a layer is made is known only when the
                // first RPU of the track has been read)
                auto layer = layerOfTrack.find(avPacket.trackNo);
                if (layer == layerOfTrack.end())
                    layer = layerOfTrack.emplace(avPacket.trackNo, -1).first;
                if (layer->second < 0 && askedForLayer[avPacket.trackNo] < 64)
                {
                    ++askedForLayer[avPacket.trackNo];
                    layer->second = m_metaDemuxer.madeLayerOfTrack(avPacket.trackNo);
                }
                if (layer->second >= 0)
                {
                    withPackets.insert(layer->second);
                    keptAround[avPacket.trackNo];
                }
            }
            if (track >= 0)
            {
                const std::set<int64_t>& kept = keptAround[track];
                const bool trackEnded = endedByCut.count(track) != 0;
                if (trackEnded || avPacket.presentTime >= m_cutEnd)
                {
                    const auto near = kept.lower_bound(avPacket.presentTime - INT_FREQ_TO_TS_FREQ);
                    noPictureOfTheTrack = near == kept.end() || *near > avPacket.presentTime + INT_FREQ_TO_TS_FREQ;
                    if (noPictureOfTheTrack && trackEnded &&
                        (kept.empty() || avPacket.presentTime > *kept.rbegin() + INT_FREQ_TO_TS_FREQ))
                        endedByCut.insert(avPacket.trackNo);
                }
            }
            else if ((endByDecoding
                          ? avPacket.decodeTime
                          : (avPacket.codecNumber == CODEC_S_PGS ? shownAt : avPacket.presentTime)) >= m_cutEnd)
                endedByCut.insert(avPacket.trackNo);
            // With cover, the first picture of the main video shown at or after the cut, kept or not: the one a disc
            // stops before, and the next part starts with. It is known once a picture decoded after its time is read.
            const bool mainShownBefore = shownBeforeEnd.count(m_cutMainVideo) != 0;
            if (coverEnd && avPacket.trackNo == m_cutMainVideo && mainShownBefore)
            {
                if (avPacket.presentTime >= m_cutEnd && (m_cutShownTo < 0 || avPacket.presentTime < m_cutShownTo))
                    m_cutShownTo = avPacket.presentTime;
                mainVideoDts = avPacket.decodeTime;
            }
            const bool shownToKnown =
                !coverEnd || !mainShownBefore || (m_cutShownTo >= 0 && mainVideoDts > m_cutShownTo);
            if (!subtitle && avPacket.decodeTime >= m_cutEnd)
            {
                const bool allEnded = std::all_of(withPackets.begin(), withPackets.end(),
                                                  [&](const int stream) { return endedByCut.count(stream) != 0; });
                if ((allEnded && shownToKnown) || avPacket.decodeTime >= m_cutEnd + 2 * INTERNAL_PTS_FREQ)
                    break;
            }
            if (endedByCut.count(avPacket.trackNo) != 0 || noPictureOfTheTrack)
            {
                leftOut(avPacket);
                continue;
            }
            // the pictures of a track with a made layer that are kept around the cut: from 2 s before it, further
            // than any picture is decoded ahead of the time it is shown at
            if (const auto kept = keptAround.find(avPacket.trackNo);
                kept != keptAround.end() && avPacket.presentTime >= m_cutEnd - 2 * INTERNAL_PTS_FREQ)
                kept->second.insert(avPacket.presentTime);
        }

        // The first picture of the main video shown at or after --cut-start: where a disc starts playing
        // (TSMuxer::setCutPlayTimes)
        if (m_cutStartCovered && avPacket.trackNo == m_cutMainVideo && avPacket.presentTime >= m_cutStart &&
            (m_cutShownFrom < 0 || avPacket.presentTime < m_cutShownFrom))
            m_cutShownFrom = avPacket.presentTime;
        firstMuxed.emplace(avPacket.trackNo, avPacket.presentTime);
        anyMuxed = true;
        // the video ends where its last picture ends; a subtitle is shown at the time of its composition segment
        // (0x16), the other segments of a display set come before it; only the first piece of a segment handed on
        // in pieces starts a segment. A segment drawn for a demux has its "PG" header and two times in front of it.
        if (avPacket.payloadSize > 0 && isCutVideo(avPacket.producer))
        {
            int64_t frame = (std::max)(avPacket.shownDuration, int64_t{0});
            if (const auto* video = dynamic_cast<const MPEGStreamReader*>(avPacket.producer);
                frame == 0 && video != nullptr && video->getFPS() > 0)
                frame = llround(static_cast<double>(INTERNAL_PTS_FREQ) / video->getFPS());
            videoFrom = videoFrom < 0 ? avPacket.presentTime : (std::min)(videoFrom, avPacket.presentTime);
            videoTo = (std::max)(videoTo, avPacket.presentTime + frame);
        }
        else if (const auto times = subtitleTimes.find(avPacket.trackNo);
                 avPacket.payloadSize > 0 && avPacket.payload != nullptr && times != subtitleTimes.end())
        {
            const int code =
                avPacket.payloadSize > 10 && avPacket.payload[0] == 'P' && avPacket.payload[1] == 'G' ? 10 : 0;
            if (subtitleUnits.count(avPacket.trackNo) > 0 ||
                (avPacket.payload[code] == 0x16 && (avPacket.packetFlags & MediaPacket::FORCE_NEW_FRAME) != 0))
                times->second.push_back(avPacket.presentTime);
        }
        if (const auto shown = pictures.find(avPacket.trackNo); shown != pictures.end() && avPacket.payloadSize > 0)
        {
            shown->second.from = (std::min)(shown->second.from, avPacket.presentTime);
            shown->second.to = (std::max)(shown->second.to, avPacket.presentTime);
        }
        if (checks)
            checks->packet(avPacket);
        if ((avPacket.packetFlags & MediaPacket::IS_IFRAME) != 0)
            followPauses();
        if (m_subStreamIndex.find(avPacket.trackNo) != m_subStreamIndex.end())
            m_subMuxer->muxPacket(avPacket);
        else
            m_mainMuxer->muxPacket(avPacket);
    }

    // a request that came with the last packet: looked at once more, after the watching has ended (see main.cpp)
    stopWatch.reset();
    if (const int sig = stopSignal(); sig != 0)
        THROW(ERR_COMMON, "The job was stopped by " << stopSignalName(sig) << " before it was finished.")
    followPauses();
    if (m_demuxMode && !m_pauses.empty())
        writeChapterFile(outFileName, true);
    if (!m_chaptersPastEnd.empty())
        LTRACE(LT_WARN, 2, m_chaptersPastEnd);
    warnSubtitlesOutsideVideo(subtitleTimes, videoFrom, videoTo);
    reportClosedPause(pictures);
    if (!m_demuxMode)
        warnFrameRate(pictures);
    if (checks)
    {
        finishScanChecks(*checks, pictures);
        ScanChecks::give(checks->lines());
        if (jsonListing::active)
            checks->toJson(jsonListing::doc().object("scan"));
    }

    // Everything is read. What follows can take a while on a large output and can still fail, so the progress line
    // stays below 100 percent (METADemuxer::updateReport) and this says what is going on.
    if (!m_finishingNote.empty())
        LTRACE(LT_INFO, 2, m_finishingNote);

    // A demux writes no times: its files all start at 0. The sound of a --cut-start begins at the cut, and the picture
    // at a key picture, before the cut (--cut-pictures=cover) or after it (inside), and nothing said by how much they
    // differ, which a mux of the files needs to know.
    const auto mainFirst = firstMuxed.find(m_cutMainVideo);
    // (the names of the sound files say it too: they carried the delay of the track that is not cut)
    if (auto* files = dynamic_cast<SingleFileMuxer*>(m_mainMuxer.get()); files && m_cutStart > 0)
        files->setCutStart(mainFirst != firstMuxed.end() ? mainFirst->second : m_cutStart,
                           mainFirst != firstMuxed.end());
    if (m_demuxMode && m_cutStart > 0 && mainFirst != firstMuxed.end())
        for (const StreamInfo& si : m_metaDemuxer.getStreamInfo())
        {
            const auto first = firstMuxed.find(si.m_streamReader->getStreamIndex());
            if (si.m_codec.empty() || si.m_codec[0] != 'A' || first == firstMuxed.end())
                continue;
            const int64_t ms = llround(static_cast<double>(first->second - mainFirst->second) * 1000.0 /
                                       static_cast<double>(INTERNAL_PTS_FREQ));
            if (ms != 0)
                LTRACE(LT_INFO, 2,
                       "The sound of track " << si.m_streamReader->getStreamIndex() << " starts " << std::llabs(ms)
                                             << " ms " << (ms > 0 ? "after" : "before")
                                             << " the first picture: give it timeshift=" << ms
                                             << "ms when these files are muxed together.");
        }

    // The places a disc playlist starts and stops playing at, before the clips are closed
    for (AbstractMuxer* muxer : {m_mainMuxer.get(), m_subMuxer.get()})
        if (auto* ts = dynamic_cast<TSMuxer*>(muxer))
            ts->setCutPlayTimes(m_cutShownFrom, m_cutShownTo);

    if (m_subMuxer)
        m_subMuxer->doFlush();
    m_mainMuxer->doFlush();

    for (auto& i : m_delayedData) asyncWriteBlock(i);

    waitForWriting();

    // What close reports was not looked at, so a file whose end could not be written was reported as a finished mux.
    bool closed = m_mainMuxer->close();
    if (m_subMuxer && !m_subMuxer->close())
        closed = false;
    for (auto& [muxer, check] : m_tstd) check->finish();

    // Drain any writes the muxers queued during flush/close, then surface a failed
    // async write (e.g. disk full at the tail of a large image) instead of silently
    // reporting success over a truncated, non-playable output.
    waitForWriting();
    if (m_fileWriter->hasError())
    {
        const std::string err = m_fileWriter->getLastError();
        m_fileWriter.reset();
        throw OutputError("Failed to write output (disk full or I/O error): " + err);
    }

    m_fileWriter.reset();
    if (!closed)
        throw OutputError("Failed to write the end of the output (disk full or I/O error)");
    // A start past the end of the sources dropped every packet, and the empty output was reported as a finished mux.
    // The sources can go on past the start and still give nothing: a video track starts at a key picture, and an
    // 8 s stream with one every 8 s cut at 7.5 s has none after the cut. That was reported as a start at or past
    // the end.
    if (m_cutStart > 0 && !anyMuxed)
    {
        std::ostringstream msg;
        msg << "--cut-start (" << static_cast<double>(m_cutStart) / INTERNAL_PTS_FREQ << "s) ";
        if (anyAfterCutStart)
            msg << "leaves nothing to mux: the sources go on after it, but a video track starts at a key picture, and "
                   "there is none after the cut. The output holds no media. Choose an earlier start.";
        else
            msg << "is at or past the end of the sources: the output holds no media.";
        throw UsageError(msg.str());
    }
    // The same at the other end is no fault of the job: subtitles alone may have nothing before --cut-end, and an empty
    // track is then what was asked for. But a transport stream of 0 bytes came without a word: a reader that draws its
    // pictures counts them as read before the cut drops them, so the check of the empty tracks saw nothing.
    if (m_cutEnd > 0 && !anyMuxed)
        LTRACE(LT_WARN, 2,
               "Warning: no track has anything before --cut-end (" << static_cast<double>(m_cutEnd) / INTERNAL_PTS_FREQ
                                                                   << "s). The output holds no media.");
    // ** A CUT THAT LEAVES THE MAIN VIDEO OUT IS NOT A SUCCESS EITHER. ** A cut inside the last picture of a film, or
    // with --cut-pictures=inside after its last key picture, kept no picture but the sound that runs a frame or two
    // past it, and the output was reported as a finished mux: a TS with one AC-3 frame and no video, a disc playlist
    // without a play item. The rule above saw that something was muxed. The track empty after a cut is not checked
    // later (checkEmptyTracks), so it is said here, with the latest start that keeps a picture.
    if (m_cutStart > 0 && !mutedByCut.empty())
        findCutLayers(m_metaDemuxer.getStreamInfo());
    if (m_cutStart > 0 && mutedByCut.count(m_cutMainVideo) != 0)
    {
        const bool cover = m_cutCover && !m_cutPassFailed;
        const auto at = [](const int64_t t) { return floatToTime(static_cast<double>(t) / INTERNAL_PTS_FREQ); };
        const auto key = lastKey.find(m_cutMainVideo);
        std::ostringstream msg;
        msg << "--cut-start (" << static_cast<double>(m_cutStart) / INTERNAL_PTS_FREQ
            << "s) leaves no picture of track " << m_cutMainVideo << ", the video: ";
        if (cover || key == lastKey.end())
            msg << "its last picture is shown from " << at(lastPicture[m_cutMainVideo])
                << ", before the cut, and nothing of it after the cut.";
        else
            msg << "with --cut-pictures=inside a video begins at a key picture at or after the cut, and its last key "
                   "picture is at "
                << at(key->second) << ".";
        msg << " The output would hold no video. Choose a start at or before "
            << at(cover || key == lastKey.end() ? lastPicture[m_cutMainVideo] : key->second);
        if (cover && key != lastKey.end())
            msg << ", where the picture begins at the key picture at " << at(key->second);
        msg << (cover ? "." : ", or --cut-pictures=cover.");
        throw UsageError(msg.str());
    }
}

int MuxerManager::addStream(const string& codecName, const string& fileName, const map<string, string>& addParams)
{
    const int rez = m_metaDemuxer.addStream(codecName, fileName, addParams);
    return rez;
}

bool MuxerManager::openMetaFile(const string& fileName)
{
    TextFile file(fileName.c_str(), File::ofRead);
    std::string str;
    std::string allMuxOpts;  // every MUXOPT line of the meta, for the muxers
    file.readLine(str);
    while (str.length() > 0)
    {
        // Spaces or tabs in front of MUXOPT are allowed, as they are on a track line (see checkBluRayMux).
        const size_t start = str.find_first_not_of(" 	");
        if (start != string::npos && strStartWith(str.substr(start), "MUXOPT"))
        {
            string line = muxOptLine(str);
            // First on the first line, as a meta file written for that output has it
            if (!m_impliedMuxOpt.empty())
            {
                line = "MUXOPT " + m_impliedMuxOpt + line.substr(6);
                m_impliedMuxOpt.clear();
            }
            // Every MUXOPT line counts. The muxers were given the last one only, so the options of an earlier line
            // (--no-pcr-on-video-pid, --vbr, --vbv-len...) were lost without a word, while the rest of the program
            // read them all.
            allMuxOpts = allMuxOpts.empty()
                             ? line
                             : allMuxOpts + line.substr(line.find(' ') == string::npos ? line.size() : line.find(' '));
            warnUnknownMuxOpts(line);
            // Refuse a bad option HERE, while the meta is still being read and no destination
            // exists. Raised any later it replaced the user existing output image with a stub.
            validateMuxOptsEarly(line);
            parseMuxOpt(line);
            m_muxOpts = allMuxOpts;  // parseMuxOpt set it to this line alone
            // Both cut values are positions from the start of the source, so an end at or before the
            // start selects nothing. That used to produce an empty file and report success, which is the
            // worst of the three possible outcomes. Refuse it and say what the two values were. It is
            // refused here, before an output exists: refused when muxing began, an existing ISO image of
            // the same name had already been emptied.
            if (m_cutEnd > 0 && m_cutEnd <= m_cutStart)
                THROW(ERR_USAGE, "Nothing to mux: --cut-end ("
                                     << m_cutEnd / INTERNAL_PTS_FREQ << "s) is not after --cut-start ("
                                     << m_cutStart / INTERNAL_PTS_FREQ
                                     << "s). Both are positions from the start of the source, so the end "
                                        "must be the later of the two.")
        }
        file.readLine(str);
    }
    file.close();
    if (!m_impliedMuxOpt.empty())  // a meta file without a MUXOPT line
    {
        const string line = "MUXOPT " + m_impliedMuxOpt;
        m_impliedMuxOpt.clear();
        parseMuxOpt(line);
    }

    m_metaDemuxer.setDemuxOutput(m_demuxMode);
    m_metaDemuxer.setDvLayerMaking(m_bluRayMode && !m_avchdMode && !m_demuxMode && !m_noDvLayer, m_ffmpeg);
    if (!m_convertStereo.empty() && m_convertAudio.empty())
        THROW(ERR_USAGE, "--convert-stereo goes with --convert-audio, which names the kind to convert to.")
    m_metaDemuxer.setAudioConversion(m_convertAudio, m_convertStereo, (m_bluRayMode || m_avchdMode) && !m_demuxMode,
                                     m_ffmpeg, m_avchdMode);
    // what a run that was killed converted (it ran no code of its own to remove it)
    audioConvert::removeLeftOver();
    // said once, also where the meta file is read twice
    static bool convertIgnoredSaid = false;
    if (!m_convertAudio.empty() && !((m_bluRayMode || m_avchdMode) && !m_demuxMode) && !convertIgnoredSaid)
    {
        convertIgnoredSaid = true;
        LTRACE(LT_WARN, 2,
               "Warning: --convert-audio is for a Blu-ray or AVCHD output; the sound of this output is left as it is. "
               "convert= on a track's line converts that track on any output.");
    }
    m_metaDemuxer.openFile(fileName);
    m_metaFileName = fileName;
    return true;
}

void MuxerManager::muxBlockFinished(const AbstractMuxer* muxer)
{
    if (muxer == m_subMuxer.get())
        m_subBlockFinished = true;
    else
        m_mainBlockFinished = true;

    if (m_subBlockFinished && m_mainBlockFinished)
    {
        for (auto& i : m_delayedData) asyncWriteBlock(i);

        m_delayedData.clear();
        m_subBlockFinished = false;
        m_mainBlockFinished = false;
    }
}

// The bytes a TS muxer writes, in the order of its file, to the T-STD check of its MPEG-2 video. A buffer handed on
// is not changed after, so what is read here is what is written.
void MuxerManager::checkTStd(const AbstractMuxer* muxer, const uint8_t* buff, const int len) const
{
    auto it = m_tstd.find(muxer);
    if (it == m_tstd.end())
    {
        const auto* ts = dynamic_cast<const TSMuxer*>(muxer);
        if (!ts)
            return;
        it = m_tstd.emplace(muxer, std::make_unique<TStdCheck>(ts->isM2TSMode() ? 192 : 188)).first;
    }
    it->second->feed(buff, static_cast<size_t>(len));
}

void MuxerManager::asyncWriteBuffer(const AbstractMuxer* muxer, uint8_t* buff, const int len,
                                    AbstractOutputStream* dstFile)
{
    checkTStd(muxer, buff, len);
    WriterData data;
    data.m_buffer = buff;
    data.m_bufferLen = len;
    data.m_mainFile = dstFile;
    data.m_command = WriterData::Commands::wdWrite;

    if (m_interleave && muxer == m_mainMuxer.get())
    {
        // do interleave of SSIF blocks. Place sub channel blocks first, delay main muxer blocks
        m_delayedData.push_back(data);
        return;
    }

    asyncWriteBlock(data);
}

void MuxerManager::asyncWriteBlock(const WriterData& data) const
{
    static constexpr int nMaxWriteQueueSize = 256 * 1024 * 1024 / DEFAULT_FILE_BLOCK_SIZE;
    while (m_fileWriter->getQueueSize() > nMaxWriteQueueSize)
    {
        Process::sleep(1);
    }
    m_fileWriter->addWriterData(data);
}

int MuxerManager::syncWriteBuffer(AbstractMuxer* muxer, const uint8_t* buff, const int len,
                                  AbstractOutputStream* dstFile) const
{
    assert(m_interleave == 0);
    checkTStd(muxer, buff, len);
    const int rez = dstFile->write(buff, len);
    dstFile->sync();
    return rez;
}

// Parse a --disc-size value: a bd25/bd50/bd100/bd128 keyword, or a raw number with an optional
// unit suffix (k/m/g = decimal 10^3/10^6/10^9; ki/mi/gi = binary; none or b = bytes).
// Returns the capacity in bytes, or 0 if the value is unparseable.
// ** ONE OPTION SAYS HOW LARGE THE DISC IS. ** A mux took the size of its disc in bytes (--disc-size) and
// --bdmv-to-iso took it in sectors (--disc-capacity): two names and two units for one fact, and the number a burning
// program shows, the sectors of the disc, had to be multiplied by 2048 for the first. A count of sectors is taken
// here too, with an s behind it (24438784s), and --bdmv-to-iso reads --disc-size as a mux does.
int64_t MuxerManager::parseDiscSize(const string& raw)
{
    const string s = strToUpperCase(trimStr(raw));
    if (s == "BD25" || s == "25")
        return BD25_CAPACITY;
    if (s == "BD50" || s == "50")
        return BD50_CAPACITY;
    if (s == "BD100" || s == "100")
        return BD100_CAPACITY;
    if (s == "BD128" || s == "128")
        return BD128_CAPACITY;
    size_t i = 0;
    while (i < s.size() && ((s[i] >= '0' && s[i] <= '9') || s[i] == '.')) ++i;
    if (i == 0)
        return 0;
    double num = 0.0;
    try
    {
        num = std::stod(s.substr(0, i));
    }
    catch (...)
    {
        return 0;
    }
    const string unit = s.substr(i);
    double mult;
    if (unit == "S")
    {
        // sectors of 2048 bytes: a whole number of them
        if (s.find('.') != string::npos)
            return 0;
        mult = 2048.0;
    }
    else if (unit.empty() || unit == "B")
        mult = 1.0;
    else if (unit == "K" || unit == "KB")
        mult = 1e3;
    else if (unit == "M" || unit == "MB")
        mult = 1e6;
    else if (unit == "G" || unit == "GB")
        mult = 1e9;
    else if (unit == "KI" || unit == "KIB")
        mult = 1024.0;
    else if (unit == "MI" || unit == "MIB")
        mult = 1024.0 * 1024.0;
    else if (unit == "GI" || unit == "GIB")
        mult = 1024.0 * 1024.0 * 1024.0;
    else
        return 0;
    // more than any disc holds: not a number the cast below can take either
    if (num * mult >= 1e15)
        return 0;
    return static_cast<int64_t>(num * mult);
}

// An option this program does not know was ignored without a word, so a misspelt one (--no-pcr-on-vide-pid) changed
// nothing and nobody was told. Each option of a MUXOPT line is checked against the ones a meta file can carry; one
// that is not among them is named. Options of --bdmv-to-iso and --lang-codes belong on the command line.
// The options of a MUXOPT line were split at spaces only, so a tab joined the texts on either side of it: after an
// option with a value, such as --cut-end=5s, the tab and what followed became part of that value without a word, and
// elsewhere the joined options were not recognised. A tab inside quotes, in a disc label for instance, is kept.
string MuxerManager::muxOptLine(const string& line)
{
    string out = line;
    bool quoted = false;
    for (char& c : out)
    {
        if (c == '"')
            quoted = !quoted;
        else if (c == '\t' && !quoted)
            c = ' ';
    }
    // A quote that is not closed took the rest of the line into one value: --label="Disc --cut-end=5s made a label
    // of all of it, and the cut was not made, without a word
    if (quoted)
        THROW(ERR_USAGE, "A quote on the MUXOPT line is not closed: " << trimStr(line))
    const size_t start = out.find_first_not_of(' ');
    return start == string::npos ? string() : out.substr(start);
}

void MuxerManager::warnUnknownMuxOpts(const string& opts)
{
    static const std::set<std::string> metaOptions = {"--allow-extra-tracks",
                                                      "--allow-oversize",
                                                      "--auto-chapters",
                                                      "--avchd",
                                                      "--bitrate",
                                                      "--blankOffset",
                                                      "--blu-ray",
                                                      "--blu-ray-v3",
                                                      "--cbr",
                                                      "--chapters-file",
                                                      "--constant-iso-hdr",
                                                      "--custom-chapters",
                                                      "--cut-at-key",
                                                      "--cut-end",
                                                      "--cut-pictures",
                                                      "--convert-audio",
                                                      "--convert-stereo",
                                                      "--cut-start",
                                                      "--demux",
                                                      "--disc-size",
                                                      "--dv-layer-picture",
                                                      "--dv-profile",
                                                      "--extra-iso-space",
                                                      "--ffmpeg",
                                                      "--inner-only",
                                                      "--insertBlankPL",
                                                      "--keep-editions",
                                                      "--label",
                                                      "--layer-break-guard",
                                                      "--layer-break-guard-before",
                                                      "--layer-break-lbn",
                                                      "--m2tsOffset",
                                                      "--maxbitrate",
                                                      "--meta-dir",
                                                      "--minbitrate",
                                                      "--mplsOffset",
                                                      "--new-audio-pes",
                                                      "--no-asyncio",
                                                      "--no-chapters",
                                                      "--no-dv-layer",
                                                      "--no-hdmv-descriptors",
                                                      "--no-layer-break-guard",
                                                      "--no-navigation",
                                                      "--no-pcr-on-video-pid",
                                                      "--playlist-clips",
                                                      "--right-eye",
                                                      "--split-chapters",
                                                      "--split-duration",
                                                      "--split-size",
                                                      "--start-time",
                                                      "--title",
                                                      "--vbr",
                                                      "--vbv-len"};
    static const std::set<std::string> commandLineOptions = {"--3d-single-copy",   "--bdmv-to-iso", "--disc-capacity",
                                                             "--keep-extra-files", "--lang-codes",  "--no-layer-fit",
                                                             "--original-order"};
    for (const auto& token : splitQuotedStr(opts.c_str(), ' '))
    {
        const string name = trimStr(token).substr(0, trimStr(token).find('='));
        if (name.empty() || name == "MUXOPT" || metaOptions.count(name))
            continue;
        if (commandLineOptions.count(name))
            LTRACE(
                LT_WARN, 2,
                "Warning: " << name << " is a command line option and has no effect in a meta file. It was ignored.");
        else
            LTRACE(LT_WARN, 2, "Warning: unknown option " << name << " in the MUXOPT line. It was ignored.");
    }
}

void MuxerManager::parseMuxOpt(const string& opts)
{
    // The muxers are made later, in preinitMux, and take their options from m_muxOpts. The blank playlist's mux
    // (muxBlankPL) comes here without a meta file, and m_muxOpts was set only where a meta file is read, so its muxer
    // got no options at all: it was not in disc mode and kept no seek index. The blank playlist came out with no play
    // item, its one mark pointing at play item 0xFFFF, and its clip information with no entry point map.
    m_muxOpts = opts;
    const vector<string> params = splitQuotedStr(opts.c_str(), ' ');
    for (auto& i : params)
    {
        vector<string> paramPair = splitOption(trimStr(i));
        if (paramPair.empty())
            continue;

        if (paramPair[0] == "--start-time" && paramPair.size() > 1)
        {
            if (paramPair[1].find(":") != string::npos)
                m_ptsOffset = llround(timeToFloat(paramPair[1]) * 90000.0);
            else
                m_ptsOffset = strToInt64(paramPair[1].c_str()) * 2;  // source in a 45Khz clock
        }
        else if (paramPair[0] == "--no-asyncio")
            setAsyncMode(false);
        else if (paramPair[0] == "--cut-at-key")
            m_cutAtKey = true;  // a cut moved to a key picture (moveCutStartToKeyPicture)
        else if (paramPair[0] == "--keep-editions")
        {
            m_keepEditions = true;
            m_metaDemuxer.setKeepEditions(true);
        }
        else if (paramPair[0] == "--playlist-clips")
        {
            const string how = paramPair.size() > 1 ? strToLowerCase(paramPair[1]) : string();
            if (how != "played" && how != "whole")
                THROW(ERR_USAGE, "--playlist-clips takes played or whole, not \""
                                     << (paramPair.size() > 1 ? paramPair[1] : "") << "\".")
            m_metaDemuxer.setPlaylistClipsPlayed(how == "played");
        }
        else if (paramPair[0] == "--cut-pictures")
        {
            const string how = paramPair.size() > 1 ? strToLowerCase(paramPair[1]) : string();
            if (how != "cover" && how != "inside")
                THROW(ERR_USAGE, "--cut-pictures takes cover or inside, not \""
                                     << (paramPair.size() > 1 ? paramPair[1] : "") << "\".")
            m_cutCover = how == "cover";
        }
        else if (paramPair[0] == "--cut-start" || paramPair[0] == "--cut-end")
        {
            if (paramPair.size() < 2)
                THROW(ERR_USAGE, "Missing value for " << paramPair[0]);
            // A value without a unit was taken in the internal clock's ticks, 5,292,000,000 a second, and a clock
            // time such as 00:01:30 as 0, which switched the cut off; both in silence.
            int64_t cut = 0;
            if (!parseTimeToTicks(paramPair[1], nullptr, &cut) || cut < 0)
                THROW(ERR_USAGE, paramPair[0] << "=" << paramPair[1]
                                              << " is not a time. Write a number followed by ms, s or min, such as "
                                                 "90s or 1.5min, or a clock time such as 00:01:30.")
            if (paramPair[0] == "--cut-start")
                setCutStart(cut);
            else
                setCutEnd(cut);
        }
        else if (paramPair[0] == "--split-duration" || paramPair[0] == "--split-size")
        {
            if (m_extraIsoBlocks == 0)
                m_extraIsoBlocks = 4;
            // Kept for getExtraISOBlocks. A missing value is refused where the split is made, and only there: a demux
            // ignores a split with a warning.
            if (paramPair.size() >= 2 && paramPair[0] == "--split-size")
                m_isoSplitBytes = checkedSplitSize(paramPair[1]);
            else if (paramPair.size() >= 2)
            {
                // Read as the split reads it (checkedSplitDuration): as whole seconds, 2000ms was 2000 s, so an image
                // split into 2 s parts got the room of one part and was refused after the mux.
                // A value the split refuses is left for it to refuse.
                int64_t ticks = 0;
                if (parseTimeToTicks(paramPair[1], "s", &ticks) && ticks > 0)
                    m_isoSplitTicks = ticks;
            }
        }
        else if (paramPair[0] == "--split-chapters")
            m_isoSplitChapters = true;
        else if (paramPair[0] == "--extra-iso-space")
        {
            if (paramPair.size() < 2)
                THROW(ERR_USAGE, "Missing value for " << paramPair[0]);
            m_extraIsoSpace = strToInt32(paramPair[1]);
            m_extraIsoBlocksGiven = true;
        }
        else if (paramPair[0] == "--blu-ray" || paramPair[0] == "--blu-ray-v3" || paramPair[0] == "--avchd")
        {
            m_bluRayMode = true;
            m_avchdMode = paramPair[0] == "--avchd";
            V3_flags |= BLURAY_OUT;
        }
        else if (paramPair[0] == "--demux")
        {
            m_demuxMode = true;
        }
        else if (paramPair[0] == "--allow-extra-tracks")
            m_allowExtraTracks = true;
        // It was looked for in the text of the line, so a label or a title holding "right-eye" made the right eye
        // the base view of a 3D disc.
        else if (paramPair[0] == "--right-eye")
            m_mvcBaseViewR = true;
        else if (paramPair[0] == "--constant-iso-hdr")
        {
            m_reproducibleIsoHeader = true;
        }
        else if (paramPair[0] == "--disc-size")
        {
            if (paramPair.size() < 2)
                THROW(ERR_USAGE, "Missing value for " << paramPair[0]);
            m_discSizeLimit = parseDiscSize(paramPair[1]);
            if (m_discSizeLimit <= 0)
                THROW(ERR_USAGE, "Invalid --disc-size value '"
                                     << paramPair[1]
                                     << "'. Use bd25/bd50/bd100/bd128, a byte count with an optional "
                                        "k/m/g/gib suffix (e.g. 25000000000, 24g, 23gib), or the sectors of "
                                        "the disc with an s behind them (e.g. 24438784s).");
        }
        else if (paramPair[0] == "--allow-oversize")
        {
            m_allowOversize = true;
        }
        // Read here as well for the fit-to-disc estimate; the transport stream muxer reads and checks them for the mux
        else if ((paramPair[0] == "--bitrate" || paramPair[0] == "--maxbitrate" || paramPair[0] == "--minbitrate") &&
                 paramPair.size() > 1)
        {
            const auto rate = static_cast<int64_t>(strToDouble(paramPair[1].c_str()) * 1000.0);
            if (paramPair[0] == "--bitrate")
                m_padRateGiven = rate;
            else if (paramPair[0] == "--maxbitrate")
                m_padMaxRate = rate;
            else
                m_padMinRate = rate;
        }
        // It was a command line option of --bdmv-to-iso only and was ignored here with a warning: an image muxed
        // directly could not keep its data on the inner part of the disc, only one made from a folder in a second step.
        else if (paramPair[0] == "--inner-only")
            m_innerOnly = true;
        // ** --no-navigation: THE TITLE WITHOUT THE FILES THAT START A DISC. ** A run into a disc folder writes
        // index.bdmv and MovieObject.bdmv each time, with their BACKUP copies, which play the title it has just
        // written. Where a disc is put together from several runs and its navigation is written by another step,
        // those of each run were written over what that step had made, or had to be replaced after each run. With
        // this option the run writes its clip, clip information and playlist, and leaves those two files alone.
        else if (paramPair[0] == "--no-navigation")
            m_noNavigation = true;
        else if (paramPair[0] == "--no-dv-layer")
            m_noDvLayer = true;
        // ** SOUND A DISC DOES NOT CARRY, CONVERTED ON A DISC OUTPUT (audioConvert). ** --convert-audio=ac3[:<kbit/s>]
        // or lpcm[:16|24[:48|96]] converts every such track of the job by the user's ffmpeg; --convert-stereo=only
        // makes it stereo, both adds a stereo track beside a track of more channels. convert= and stereo= on a track's
        // line choose for that track.
        else if (paramPair[0] == "--convert-audio")
        {
            if (paramPair.size() < 2 || trimStr(paramPair[1]).empty())
                THROW(ERR_USAGE, "Missing value for --convert-audio: ac3, ac3:<kbit/s>, lpcm or lpcm:<16|24>[:<48|96>]")
            m_convertAudio = trimStr(paramPair[1]);
            audioConvert::Spec probe;
            if (const std::string why = audioConvert::parse(m_convertAudio, probe); !why.empty())
                THROW(ERR_USAGE, "--convert-audio=" << m_convertAudio << ": " << why << ".")
        }
        else if (paramPair[0] == "--convert-stereo")
        {
            m_convertStereo = paramPair.size() < 2 ? std::string() : strToLowerCase(trimStr(paramPair[1]));
            if (m_convertStereo != "only" && m_convertStereo != "both")
                THROW(ERR_USAGE,
                      "--convert-stereo takes only (the converted track is stereo) or both (a stereo "
                      "track is added beside a track of more channels).")
        }
        else if (paramPair[0] == "--ffmpeg")
        {
            if (paramPair.size() < 2)
                THROW(ERR_USAGE, "Missing value for " << paramPair[0]);
            m_ffmpeg = unquoteStr(trimStr(paramPair[1]));
            UtfConverter::metaTextToUtf8(m_ffmpeg);
        }
        // The picture a made Dolby Vision second layer is written with (dvLayerPicture.h), as a file
        else if (paramPair[0] == "--dv-layer-picture")
        {
            if (paramPair.size() < 2)
                THROW(ERR_USAGE, "Missing value for " << paramPair[0]);
            std::string name = unquoteStr(trimStr(paramPair[1]));
            UtfConverter::metaTextToUtf8(name);
            if (const std::string why = dvLayer::takeFile(name); !why.empty())
                THROW(ERR_USAGE, "--dv-layer-picture: " << name << " cannot be used as the picture of a second "
                                                        << "Dolby Vision layer: " << why << ".")
        }
        else if (paramPair[0] == "--meta-dir")
        {
            if (paramPair.size() < 2)
                THROW(ERR_USAGE, "Missing value for " << paramPair[0]);
            m_metaDir = unquoteStr(trimStr(paramPair[1]));
            UtfConverter::metaTextToUtf8(m_metaDir);
        }
        else if (paramPair[0] == "--no-layer-break-guard")
            m_noLayerBreakGuard = true;
        else if (paramPair[0] == "--layer-break-guard")
        {
            if (paramPair.size() < 2)
                THROW(ERR_USAGE, "Missing value for " << paramPair[0]);
            if (const std::string err = parseGuardMB(paramPair[0], paramPair[1], m_layerBreakGuardMB); !err.empty())
                THROW(ERR_USAGE, err);
        }
        else if (paramPair[0] == "--layer-break-guard-before")
        {
            if (paramPair.size() < 2)
                THROW(ERR_USAGE, "Missing value for " << paramPair[0]);
            if (const std::string err = parseGuardMB(paramPair[0], paramPair[1], m_layerBreakGuardBeforeMB);
                !err.empty())
                THROW(ERR_USAGE, err);
        }
        else if (paramPair[0] == "--no-chapters")
            m_noChapters = m_noChaptersTyped = true;
        // An empty list is a list: the window writes it when every line of its chapter box was deleted. It was read as
        // no list at all, and the source's chapters came back. A list of empty places only (;) is empty as well.
        else if (paramPair[0] == "--custom-chapters" &&
                 (paramPair.size() < 2 || trimStr(paramPair[1]).find_first_not_of("; \t\"") == std::string::npos))
            m_noChapters = true;
        else if (paramPair[0] == "--layer-break-lbn")
        {
            if (paramPair.size() < 2)
                THROW(ERR_USAGE, "Missing value for " << paramPair[0]);
            // One sector for BD-R/RE DL, or a comma-separated list for BDXL (100 GB = 2 breaks,
            // 128 GB = 3): e.g. --layer-break-lbn=15768576,31537152
            // one reading, shared with the --bdmv-to-iso path
            std::vector<std::string> warnings;
            if (const std::string err = parseLayerBreakList(paramPair[1], m_layerBreakLbns, warnings); !err.empty())
                THROW(ERR_USAGE, "Invalid --layer-break-lbn value '" << paramPair[1] << "': " << err);
            for (const auto& warning : warnings) LTRACE(LT_WARN, 2, "Warning: " << warning);
        }
    }
    // --inner-only works out the zeros at each layer break itself, from the disc and the data, so a guard given by
    // hand on the same line is one of two answers to one question. On a meta line the two
    // exclude each other and the job ends before anything is written, naming both, as the window's tick already does
    // by greying the guard boxes. The mux printed one line saying the guard is not used and went on with rc 0, so a
    // script that asked for a 64 MB guard got another padding without an error. --bdmv-to-iso keeps taking both, as
    // it did when it was released.
    if (m_innerOnly && (m_layerBreakGuardMB >= 0 || m_layerBreakGuardBeforeMB >= 0))
    {
        const char* guardName = m_layerBreakGuardMB >= 0 && m_layerBreakGuardBeforeMB >= 0
                                    ? "--layer-break-guard and --layer-break-guard-before"
                                : m_layerBreakGuardMB >= 0 ? "--layer-break-guard"
                                                           : "--layer-break-guard-before";
        THROW(ERR_USAGE, "--inner-only and " << guardName
                                             << " cannot be used together. --inner-only works out its own padding at "
                                                "the layer break from the size of the disc. Remove one of the two. "
                                                "Nothing has been written.")
    }
    // A guard given by size is written, and the line says the other option is not used.
    if (m_noLayerBreakGuard && (m_layerBreakGuardMB >= 0 || m_layerBreakGuardBeforeMB >= 0))
        LTRACE(LT_WARN, 2,
               "Warning: --no-layer-break-guard and a guard size are both given; the guard of the size given is "
               "used.");
}

void MuxerManager::findCutLayers(const std::vector<StreamInfo>& ci)
{
    if (m_cutLayersKnown)
        return;
    // In the order of the meta file, the order the transport stream muxer tells the layers apart in: a Dolby
    // Vision stream is an enhancement layer only when a main video came before it (profiles 5 and 8 have one
    // stream, and it is the main video).
    m_cutLayersKnown = true;
    int mainVideos = 0;
    for (const StreamInfo& si : ci)
    {
        if (!isCutVideo(si.m_streamReader))
            continue;
        const auto* reader = dynamic_cast<const MPEGStreamReader*>(si.m_streamReader);
        const auto* h264 = dynamic_cast<const H264StreamReader*>(reader);
        if (reader != nullptr && (si.m_isSubStream || (h264 != nullptr && h264->isSubStream()) ||
                                  (reader->getStreamHDR() == 4 && mainVideos > 0)))
            m_cutLayers.insert(si.m_streamReader->getStreamIndex());
        else if (!si.m_streamReader->isSecondary())
        {
            if (mainVideos++ == 0)
                m_cutMainVideo = si.m_streamReader->getStreamIndex();
        }
    }
}

// A video that a cut begins at a key picture: every video a parser reads, and a video copied from an MP4 file into a
// Matroska one, whose key pictures the source marks
bool MuxerManager::isCutVideo(const BaseAbstractStreamReader* reader)
{
    return dynamic_cast<const MPEGStreamReader*>(reader) != nullptr ||
           dynamic_cast<const VideoCopyStreamReader*>(reader) != nullptr;
}

// A pass of its own over the sources, before the mux (findCutKeyPictures, moveCutStartToKeyPicture), from the same
// meta file and with the same settings, which gives the same times. Each packet goes to onPacket until it returns
// false or the sources end. Returns why the sources could not be read, or nothing.
std::string MuxerManager::readCutPass(const std::function<bool(const MediaPacket&)>& onPacket) const
{
    // The pass says nothing: what its readers have to say, the mux says again
    struct NullBuffer final : std::streambuf
    {
        int overflow(const int c) override { return traits_type::not_eof(c); }
    };
    struct Silence
    {
        NullBuffer null;
        std::streambuf* out = std::cout.rdbuf(&null);
        std::streambuf* err = std::cerr.rdbuf(&null);
        // its warnings are not the job's, and a warning given once a file is given by the mux, not used up here
        const bool wasSilent = traceWarnings::silent;
        Silence() { traceWarnings::silent = true; }
        Silence(const Silence&) = delete;
        Silence& operator=(const Silence&) = delete;
        ~Silence()
        {
            std::cout.rdbuf(out);
            std::cerr.rdbuf(err);
            traceWarnings::silent = wasSilent;
        }
    };
    std::string failure;
    {
        Silence silence;
        try
        {
            METADemuxer pass(m_readManager);
            pass.takeSettingsOf(m_metaDemuxer);
            pass.setQuiet(true);
            pass.openFile(m_metaFileName);
            std::vector<StreamInfo>& ci = pass.getCodecInfo();
            if (ci.size() != m_metaDemuxer.getStreamInfo().size())
                throw std::runtime_error("the meta file gave other tracks");
            for (size_t i = 0; i < ci.size(); ++i)
            {
                if (auto* h264 = dynamic_cast<H264StreamReader*>(ci[i].m_streamReader))
                    h264->setStartPTS(m_ptsOffset);
                ci[i].read();
                if (i < m_discoveryData.size() && m_discoveryData[i].discovered)
                    ci[i].m_streamReader->applyDiscoveryData(m_discoveryData[i]);
                else if (auto* ac3 = dynamic_cast<AC3StreamReader*>(ci[i].m_streamReader))
                    ac3->lookForTrueHD();
            }
            MediaPacket packet;
            while (pass.readPacket(packet) != BufferedReader::DATA_EOF)
            {
                // a stop request is acted on here too: the search reads a source as far as the cut, which can be an
                // hour into it, and a request that came after a conversion (which watches for it) waited for that.
                // It ends the search; the job ends after it (below, outside the catch of the search)
                if (stopSignal() != 0 || !onPacket(packet))
                    break;
            }
        }
        catch (const std::exception& e)
        {
            failure = e.what();
        }
        catch (...)
        {
            failure = "unknown error";
        }
    }
    // the search was ended by a stop request (above): the job ends here, the readers of the search closed
    if (stopSignal() != 0)
        THROW(ERR_COMMON, "The job was stopped by " << stopSignalName(stopSignal()) << " before it was finished.")
    return failure;
}

// ** --cut-at-key: EVERY STREAM BEGINS AT A KEY PICTURE. ** A video that is not encoded again can only begin at a key
// picture, so, without this option, the picture begins before the sound with cover, and after it with inside, by up to
// a group of pictures, often several seconds. --cut-at-key moves --cut-start to the time of the main video's key
// picture that cover begins at, the last one at or before it, or, with inside, to the first one at or after it. It does
// so once the meta file is read and before anything takes the cut (the chapters, the disc playlist, the size estimate),
// so the cut is then as if --cut-start had been that time: the picture, the sound and the subtitles all begin there,
// and the cover pass is not needed (findCutKeyPictures).
void MuxerManager::moveCutStartToKeyPicture()
{
    if (!m_cutAtKey || m_cutMoved)
        return;
    m_cutKeySearched = true;
    if (m_cutStart <= 0)
    {
        LTRACE(LT_WARN, 2, "Warning: --cut-at-key does nothing without --cut-start.");
        return;
    }
    // The main video only: its readers have read nothing yet, so a Dolby Vision enhancement layer is not known for
    // one, and the layers are found again once they have (findCutLayers in doMux)
    findCutLayers(m_metaDemuxer.getStreamInfo());
    const int mainVideo = m_cutMainVideo;
    m_cutLayersKnown = false;
    m_cutLayers.clear();
    m_cutMainVideo = -1;
    if (mainVideo < 0)
        return;  // no video to wait for: the cut is where it was asked
    if (!m_discovered)
        m_discoveryData = m_metaDemuxer.discoverStreams();
    m_discovered = true;
    const bool before = m_cutCover;
    LTRACE(LT_INFO, 2,
           "Looking for the key picture at or " << (before ? "before" : "after") << " --cut-start ("
                                                << floatToTime(static_cast<double>(m_cutStart) / INTERNAL_PTS_FREQ)
                                                << ")...");
    // A picture less than half a millisecond from the cut is at it, as in the mux: a Matroska file keeps its times in
    // whole milliseconds (see doMux)
    constexpr int64_t near = INTERNAL_PTS_FREQ / 2000;
    int64_t key = 0;
    bool found = false;
    bool reaches = false;  // before: the video has a picture shown at or after the cut
    const std::string failure = readCutPass(
        [&](const MediaPacket& packet)
        {
            if (packet.trackNo != mainVideo)
                return true;
            const bool isKey = (packet.packetFlags & MediaPacket::IS_IFRAME) != 0;
            if (!before)
            {
                if (!isKey || packet.presentTime < m_cutStart - near)
                    return true;
                key = packet.presentTime;
                found = true;
                return false;
            }
            if (isKey && packet.presentTime <= m_cutStart + near)
            {
                key = packet.presentTime;
                found = true;
            }
            if (packet.presentTime >= m_cutStart - near)
                reaches = true;
            // A picture decoded after the cut is shown after it as well, and so is every one after it
            return packet.decodeTime <= m_cutStart + near;
        });
    m_cutPassFailed = !failure.empty();  // the start falls back to inside, with its messages
    if (!failure.empty())
    {
        LTRACE(LT_WARN, 2,
               "Warning: the key picture " << (before ? "before" : "after") << " --cut-start could not be found ("
                                           << failure
                                           << "). The picture begins at the first key picture after the cut, the "
                                              "sound and subtitles at the cut.");
        return;
    }
    // No key picture after the cut, or a video that ends before it: the mux says so, as with inside. A cover video
    // with no key picture at or before the cut keeps the cover pass (findCutKeyPictures). One that ends before the cut
    // does not: that pass would read the sources to their end again and find the same.
    m_cutPastMainVideo = before && !reaches;
    if (!found || m_cutPastMainVideo)
        return;
    m_cutMoved = true;
    // ** A KEY PICTURE AT 0 IS CUT AT AS WELL. ** The time of a source is counted from its first key picture, so a
    // recording that begins inside a group of pictures has its sound before 0, up to a group of pictures, which would
    // begin before the picture. A cut at 0 is a cut at 1 tick that keeps every track from 0 (doMux), as a cut at 1 tick
    // alone would drop a sound frame at 0. A key picture before 0 (a video moved earlier by a timeshift) cannot be cut
    // at: nothing is cut at the start, and that is said.
    if (key < -near)
    {
        LTRACE(LT_WARN, 2,
               "Warning: with --cut-at-key, the cut begins at the key picture at or before --cut-start, which is "
                   << llround(static_cast<double>(-key) * 1000.0 / INTERNAL_PTS_FREQ)
                   << " ms before the start of the sources, where nothing can be cut: the start is not cut, and the "
                      "picture can begin before the sound and subtitles.");
        m_cutStart = 0;
        return;
    }
    const int64_t ms = llround(static_cast<double>(key - m_cutStart) * 1000.0 / INTERNAL_PTS_FREQ);
    if (ms != 0)
        LTRACE(LT_INFO, 2,
               "The picture, sound and subtitles begin at the key picture at "
                   << floatToTime(static_cast<double>((std::max)(key, int64_t{0})) / INTERNAL_PTS_FREQ) << ", "
                   << std::llabs(ms) << " ms " << (ms > 0 ? "after" : "before") << " --cut-start.");
    if (key <= near)
    {
        m_cutStart = 1;
        m_cutFromZero = true;
    }
    else
        m_cutStart = key;
    if (m_cutEnd > 0 && m_cutEnd <= m_cutStart)
        THROW(ERR_USAGE, "Nothing to mux: with --cut-at-key, the cut begins at the key picture "
                             << (before ? "at or before" : "at or after") << " --cut-start, at "
                             << floatToTime(static_cast<double>(m_cutStart) / INTERNAL_PTS_FREQ)
                             << ", which is not before --cut-end ("
                             << floatToTime(static_cast<double>(m_cutEnd) / INTERNAL_PTS_FREQ) << ").")
}

// ** --cut-pictures=cover: THE PICTURE OF A --cut-start BEGINS AT THE KEY PICTURE AT OR BEFORE THE CUT. ** A video that
// is not encoded again can begin only at a key picture, and it began at the first one after the cut: the pictures
// between the cut and that key picture were in no part of a film cut in two, up to a group of pictures, 0.44 s
// on a DVD source. It now begins at the last key picture at or before the cut, so that every picture after the cut is
// there; the sound and the subtitles still begin at the cut, and a disc playlist starts playing at the first picture
// shown at or after it (TSMuxer::setCutPlayTimes), so a player does not show the pictures before it.
//
// That key picture is known only once a picture decoded after the cut has been read, and the muxer asks a reader for
// what goes with a packet when it takes it, from the reader's state at that moment, so the packets cannot be held back
// until then. The sources are read up to the cut by a pass of their own first, from the same meta file and with the
// same settings, which gives the same times: each video's last key picture with a time at or before the cut. Should
// the mux not meet a key picture at that time, it begins at the first one after it, as before at worst.
void MuxerManager::findCutKeyPictures()
{
    // --cut-at-key whose pass failed: this one would fail as well, and say so a second time
    if (m_cutStart <= 0 || !m_cutCover || m_cutMoved || (m_cutAtKey && m_cutPassFailed) || m_cutPastMainVideo ||
        m_metaFileName.empty())
        return;
    const std::vector<StreamInfo>& main = m_metaDemuxer.getStreamInfo();
    std::set<int> own;  // the videos that begin at a key picture of their own
    for (const StreamInfo& si : main)
        if (isCutVideo(si.m_streamReader) && m_cutLayers.count(si.m_streamReader->getStreamIndex()) == 0)
            own.insert(si.m_streamReader->getStreamIndex());
    if (own.empty())
        return;
    LTRACE(LT_INFO, 2,
           "Looking for the key picture at or before --cut-start ("
               << floatToTime(static_cast<double>(m_cutStart) / INTERNAL_PTS_FREQ) << ")...");

    std::map<int, int64_t> found;
    // A picture decoded after the cut is shown after it as well, and so is every one after it
    std::set<int> past;
    std::set<int> reaches;  // the videos with a picture shown at or after the cut
    const std::string failure = readCutPass(
        [&](const MediaPacket& packet)
        {
            if (own.count(packet.trackNo) == 0)
                return true;
            // ** A KEY PICTURE ON THE CUT IS THE ONE THE PICTURE BEGINS WITH. ** The time of a picture is counted
            // from the length of a frame, and where a file gives that length rounded (a Matroska file, in ns),
            // the key picture at 4 s stands some billionths of a second after 4 s. A cut at 4 s then did not
            // take it as "at or before the cut" and began with the key picture before it, seconds earlier. A key
            // picture within one tick of the 90 kHz clock after the cut is on the cut.
            if ((packet.packetFlags & MediaPacket::IS_IFRAME) && packet.presentTime < m_cutStart + INT_FREQ_TO_TS_FREQ)
                found[packet.trackNo] = packet.presentTime;
            if (packet.presentTime >= m_cutStart)
                reaches.insert(packet.trackNo);
            if (packet.decodeTime > m_cutStart)
                past.insert(packet.trackNo);
            return past.size() < own.size();
        });
    // A video that ends before the cut keeps the rule of inside: it gives nothing, and a cut at or past the end of the
    // sources is refused as before, with the output that was there kept
    for (auto it = found.begin(); it != found.end();)
        it = reaches.count(it->first) != 0 ? std::next(it) : found.erase(it);
    m_cutPassFailed = !failure.empty();
    if (!failure.empty())
    {
        LTRACE(LT_WARN, 2,
               "Warning: the key picture before --cut-start could not be found ("
                   << failure << "). The picture begins at the first key picture after the cut.");
        return;
    }
    m_cutKeyFrom = found;
    // A layer begins with the main video (keptAfterCutStart): its packets before that are not dropped by their time
    const auto mainKey = found.find(m_cutMainVideo);
    m_cutStartCovered = mainKey != found.end();
    if (mainKey != found.end())
        for (const int layer : m_cutLayers) m_cutKeyFrom[layer] = mainKey->second;
    if (mainKey != found.end() && cutKeyBefore(mainKey->second) > 0)
        LTRACE(LT_INFO, 2,
               "The picture begins at the key picture at "
                   << floatToTime(static_cast<double>(mainKey->second) / INTERNAL_PTS_FREQ) << ", "
                   << llround(static_cast<double>(m_cutStart - mainKey->second) * 1000.0 / INTERNAL_PTS_FREQ)
                   << " ms before the cut; the sound and subtitles begin at the cut.");
}

// How long before --cut-start a key picture is, in whole ticks of the 90 kHz clock. A key picture on the cut whose
// time came through another clock (the ns of a Matroska file) is a few internal ticks before it, and moved the
// chapters by 11 ns.
int64_t MuxerManager::cutKeyBefore(const int64_t key) const
{
    return key < m_cutStart ? (m_cutStart - key) / INT_FREQ_TO_TS_FREQ * INT_FREQ_TO_TS_FREQ : 0;
}

// --cut-pictures=cover with a --cut-start: the chapters of the cut are times from the cut (moveChaptersByCut,
// readSourceChapters), and the outputs that are timed from their first picture now start before it
void MuxerManager::applyCutOrigin()
{
    if (!m_cutStartCovered)
        return;
    // A transport stream: a --split-chapters part starts at the key picture of its chapter, counted from the cut, not
    // from the first packet
    for (AbstractMuxer* muxer : {m_mainMuxer.get(), m_subMuxer.get()})
        if (auto* ts = dynamic_cast<TSMuxer*>(muxer))
            ts->setChapterOrigin(m_cutStart);
    // Matroska: time 0 is the first picture
    int64_t origin = m_cutStart;
    for (const auto& [stream, from] : m_cutKeyFrom) origin = (std::min)(origin, from);
    if (auto* mkv = dynamic_cast<MatroskaMuxer*>(m_mainMuxer.get()); mkv != nullptr && cutKeyBefore(origin) > 0)
        mkv->setCutOrigin(cutKeyBefore(origin));
}

// A cut that does not start at the beginning kept every packet from the cut time on, so its video began with whatever
// picture came next. A picture other than an I-frame cannot be decoded without the ones before it, and a stream from
// MP4 or Matroska holds its parameter sets once, ahead of its first picture, which the cut had dropped: such a cut
// gave sound but no picture at all. Each video now begins with a key picture, at or before the cut (cover) or at or
// after it (inside), and that picture is told it opens a new file, the way the first picture of a split part is, so
// the reader writes the parameter sets in front of it when its group has none. The pictures shown before it are left
// out: none of them could be shown. A layer that only adds to another video (the second view of a 3D stream, a Dolby
// Vision enhancement layer) begins at the same picture as the main video rather than at an I-frame of its own. Audio
// and subtitles keep to the cut time, as before. A video copied from an MP4 file into a Matroska one began at any
// picture, one that could not be decoded: it begins at a key picture as well.
bool MuxerManager::keptAfterCutStart(MediaPacket& avPacket)
{
    auto* video = dynamic_cast<AbstractStreamReader*>(avPacket.producer);
    if (!isCutVideo(video))
        return true;
    findCutLayers(m_metaDemuxer.getStreamInfo());
    const auto begun = m_cutVideoFrom.find(avPacket.trackNo);
    if (begun != m_cutVideoFrom.end())
        return avPacket.presentTime >= begun->second;
    if (m_cutLayers.count(avPacket.trackNo) > 0)
    {
        if (m_cutVideoStart < 0 || avPacket.presentTime < m_cutVideoStart)
            return false;
    }
    else
    {
        if (!(avPacket.packetFlags & MediaPacket::IS_IFRAME))
            return false;
        if (m_cutVideoStart < 0 && !video->isSecondary())
            m_cutVideoStart = avPacket.presentTime;
        // The safety net of findCutKeyPictures: said, not hidden
        const auto key = m_cutKeyFrom.find(avPacket.trackNo);
        if (key != m_cutKeyFrom.end() && avPacket.presentTime != key->second)
            LTRACE(LT_WARN, 2,
                   "Warning: track " << avPacket.trackNo << " has no key picture at "
                                     << floatToTime(static_cast<double>(key->second) / INTERNAL_PTS_FREQ)
                                     << " in the mux; it begins at the one at "
                                     << floatToTime(static_cast<double>(avPacket.presentTime) / INTERNAL_PTS_FREQ)
                                     << ".");
    }
    // A layer keeps every picture of the main video's from its first one on. With its own first picture as the
    // bound, a layer whose pictures are reordered otherwise than the main video's lost the ones decoded after it and
    // shown before it: the enhancement layer of a Dolby Vision file began 2 pictures after its base layer.
    m_cutVideoFrom[avPacket.trackNo] = m_cutLayers.count(avPacket.trackNo) > 0 ? m_cutVideoStart : avPacket.presentTime;
    video->onSplitEvent();
    return true;
}

void MuxerManager::waitForWriting() const
{
    while (!m_fileWriter->isQueueEmpty()) Process::sleep(1);
}

std::unique_ptr<AbstractMuxer> MuxerManager::createMuxer() { return m_factory.newInstance(this); }

// ** THE FIT-TO-DISC ESTIMATE DID NOT COUNT THE NULL PACKETS OF A CONSTANT BITRATE. **
//
// It is the size of the sources and five per cent, which holds while the muxer writes what it is given. With
// --bitrate it pads every second up to the rate, and the output is the rate times the length, whatever the sources
// hold: an image of 449 MB was estimated at 208 MB and passed for a disc of 300 MB. The rate padded to is the one
// TSMuxer::parseMuxOpt settles on: --bitrate, held to --maxbitrate when that is lower; without --bitrate, --minbitrate
// under a --maxbitrate (alone it pads nothing). The length is what the sources state, less a cut. The rate counts the
// 192 bytes of each packet of a disc's clip, its four byte arrival time included, so the clip is the rate times the
// length: the estimate took each packet as 188 bytes of the rate and 192 in the clip, and came out 2.1 percent high,
// so that a constant bitrate disc which fits by less than that was refused, or lost its layer break guard.
static int64_t padRateOf(const int64_t given, const int64_t maxRate, const int64_t minRate)
{
    if (given > 0)
        return maxRate > 0 ? (std::min)(given, maxRate) : given;
    if (maxRate > 0 && minRate > 0)
        return (std::min)(minRate, maxRate);
    return 0;
}

bool MuxerManager::paddedLengthUnknown()
{
    return padRateOf(m_padRateGiven, m_padMaxRate, m_padMinRate) > 0 && paddedOutputSize() == 0;
}

bool MuxerManager::splitWritesParts(const bool matroska)
{
    if (m_isoSplitBytes > 0 || m_isoSplitTicks > 0)
        return true;
    if (!m_isoSplitChapters)
        return false;
    if (matroska)
        return true;
    // as preinitMux hands the chapters to the muxer, and TSMuxer::setChapters drops a mark at the start
    if (!m_chapters.empty())
        return std::any_of(m_chapters.begin(), m_chapters.end(), [](const double seconds) { return seconds > 0.0; });
    const std::vector<AVChapter> source = sourceChapters();
    return std::any_of(source.begin(), source.end(), [](const AVChapter& chapter) { return chapter.start > 0; });
}

int64_t MuxerManager::paddedOutputSize()
{
    const int64_t rate = padRateOf(m_padRateGiven, m_padMaxRate, m_padMinRate);
    if (rate <= 0)
        return 0;
    const auto toNano = [](const int64_t pts)
    { return static_cast<int64_t>(static_cast<double>(pts) * 1e9 / static_cast<double>(INTERNAL_PTS_FREQ)); };
    const int64_t stated = m_metaDemuxer.statedDurationNano(true);
    if (stated <= 0)
        return 0;
    const int64_t fromNano = m_cutStart > 0 ? toNano(m_cutStart) : 0;
    const int64_t toEndNano = m_cutEnd > 0 ? (std::min)(toNano(m_cutEnd), stated) : stated;
    if (toEndNano <= fromNano)
        return 0;
    // 3D is written as two transport streams, one for each view (preinitMux), and each is padded to the rate
    int views = 1;
    if (m_allowStereoMux)
        for (const StreamInfo& si : m_metaDemuxer.getStreamInfo())
            if (si.m_isSubStream)
                views = 2;
    const double bytes = static_cast<double>(rate) / 8.0 * static_cast<double>(toEndNano - fromNano) / 1e9 * views;
    return static_cast<int64_t>(bytes);
}

// ** THE FIT-TO-DISC ESTIMATE COUNTED THE WHOLE SOURCE FILES. **
//
// A cut of a minute out of a clip larger than a BD-25 was estimated at more than the whole clip and refused for a
// BD-25 before the mux, and a cut that fits a BD-50 lost the layer break guard as "not fitting" it. The cut takes its
// share of the stated length, a quarter more and a point, as the rate of a part can run above the average of the whole;
// without a stated length the whole sources are counted, as before.
int64_t MuxerManager::muxedSourceSize()
{
    const int64_t size = m_metaDemuxer.selectedSourceSize();
    if (m_cutStart <= 0 && m_cutEnd <= 0)
        return size;
    const auto toNano = [](const int64_t pts)
    { return static_cast<int64_t>(static_cast<double>(pts) * 1e9 / static_cast<double>(INTERNAL_PTS_FREQ)); };
    const int64_t stated = m_metaDemuxer.statedDurationNano(true);
    if (stated <= 0)
        return size;
    const int64_t fromNano = m_cutStart > 0 ? toNano(m_cutStart) : 0;
    const int64_t toEndNano = m_cutEnd > 0 ? (std::min)(toNano(m_cutEnd), stated) : stated;
    if (toEndNano <= fromNano)
        return size;
    const double share =
        (std::min)(1.0, static_cast<double>(toEndNano - fromNano) / static_cast<double>(stated) * 1.25 + 0.01);
    return static_cast<int64_t>(static_cast<double>(size) * share);
}

AbstractMuxer* MuxerManager::getMainMuxer() const { return m_mainMuxer.get(); }

AbstractMuxer* MuxerManager::getSubMuxer() const { return m_subMuxer.get(); }

bool MuxerManager::isStereoMode() const { return m_subMuxer != nullptr; }

void MuxerManager::setAllowStereoMux(const bool value) { m_allowStereoMux = value; }

int MuxerManager::getDefaultAudioTrackIdx() const
{
    std::string paramVal;
    return seekDefaultTrack(m_metaDemuxer.getStreamInfo(), paramVal,
                            [](auto&& streamInfo) { return streamInfo.m_codec[0] == 'A'; });
}

int MuxerManager::getDefaultSubTrackIdx(SubTrackMode& mode) const
{
    std::string paramVal;
    // Counted as a disc numbers its subtitles: the eyes of a stereo subtitle, its aligned subtitles (srcpgpart) and
    // picture-in-picture subtitles (srcpip) are no entries of the PG list. Counted with them, the disc start of a
    // stereo subtitle marked default selected its left eye.
    const auto idx = seekDefaultTrack(m_metaDemuxer.getStreamInfo(), paramVal,
                                      [](auto&& streamInfo)
                                      {
                                          return streamInfo.m_codec[0] == 'S' &&
                                                 streamInfo.m_codec != igsCodecInfo.programName &&
                                                 !streamInfo.m_addParams.count("srcpgpart") &&
                                                 !streamInfo.m_addParams.count("srcpip");
                                      });
    if (idx != -1)
    {
        // Read as the Matroska output reads it: default=Forced, yes and 1 gave a disc no default subtitle, with only
        // a warning, while a Matroska output marked the track. A value that is none of them is refused with the track.
        mode = defaultParamKind(paramVal) == 2 ? SubTrackMode::Forced : SubTrackMode::All;
    }
    return idx;
}
