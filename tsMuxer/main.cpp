// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#include <fs/directory.h>
#include <fs/discImage.h>
#include <fs/file.h>
#include <fs/nameAlias.h>
#include <fs/systemlog.h>
#include <fs/textfile.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <thread>
#include <vector>

#include <cerrno>
#include <climits>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "aac.h"
#include "audioConvert.h"
#include "batchRunner.h"
#include "bdSsifImport.h"
#include "blank_patterns.h"
#include "blurayHelper.h"
#include "chapterFile.h"
#include "discMeta.h"
#include "discTitles.h"
#include "dvdTitles.h"
#include "encryptedInput.h"
#include "h264StreamReader.h"
#include "hevcStreamReader.h"
#include "iso_writer.h"
#include "jsonListing.h"
#include "matroskaDemuxer.h"
#include "matroskaMuxer.h"
#include "metaDemuxer.h"
#include "movDemuxer.h"
#include "mpegStreamReader.h"
#include "muxerManager.h"
#include "pgsStreamReader.h"
#include "sampleCutter.h"
#include "scanChecks.h"
#include "simplePacketizerReader.h"
#include "singleFileMuxer.h"
#include "streamReport.h"
#include "subTrackFilter.h"
#include "tsDemuxer.h"
#include "tsMuxer.h"
#include "utfcodec.h"
#include "vodCoreException.h"

using namespace std;

BufferedReaderManager readManager(2, DEFAULT_FILE_BLOCK_SIZE, DEFAULT_FILE_BLOCK_SIZE + MAX_AV_PACKET_SIZE,
                                  DEFAULT_FILE_BLOCK_SIZE / 2);
TSMuxerFactory tsMuxerFactory;
MatroskaMuxerFactory matroskaMuxerFactory;
SingleFileMuxerFactory singleFileMuxerFactory;

// An error about the output: what main says it is, and a write the system refused (fs/file.h, FileWriteError), which
// the writers that write directly let through as it came (#74)
static bool aboutOutput(const std::exception& e)
{
    return dynamic_cast<const OutputError*>(&e) != nullptr || dynamic_cast<const FileWriteError*>(&e) != nullptr;
}

// ** A STOP WHILE THE OUTPUT IS FINISHED REMOVES IT TOO. ** Only the mux loop looked at a stop request: one that came
// after it, while the index, the clips, the playlists or the image were written, ended the program at once (exit code
// 4), and the whole new output stayed beside the old one under its temporary name, 8 GB in one case (the window's Abort
// of a queue at that moment, Ctrl+Break, SIGTERM). The job's whole run is watched now, and the request is acted on
// just before the new output takes the place of the old one: it is removed as after a stop in the loop, and the old
// output stays. A request during that last step is taken after it, when the output is complete.
struct FinishWatch
{
    FinishWatch() { setStopWatched(true); }
    ~FinishWatch() { setStopWatched(false); }
    FinishWatch(const FinishWatch&) = delete;
    FinishWatch& operator=(const FinishWatch&) = delete;
};
static void stopBeforeCommit()
{
    if (const int sig = stopSignal(); sig != 0)
        THROW(ERR_COMMON, "The job was stopped by " << stopSignalName(sig) << " before it was finished.")
}

// A UTF-8 path for std::filesystem. On Windows a long one gets the \\?\ prefix (windowsPath), as every file tsMuxeR
// opens does: without it the old output kept until a new one is complete, and the image of --bdmv-to-iso, were not
// found on a path of 248 characters or more.
// ** A NAME THAT IS NOT UTF-8 IS A NAME TOO. ** On Windows the path was made from the bytes as UTF-8, which ends with
// an exception for bytes that are none: a meta file saved in the code page of the system names its sources so, and the
// mux ended with the bare line "No mapping for the Unicode character exists in the target multi-byte code page." and
// exit 2, though the files open by those names (toWide). The path is made as a file is opened: from UTF-8, and from the
// code page of the system for a name that is not UTF-8; a UTF-8 name gives the path it gave.
static std::filesystem::path fsPath(const string& utf8)
{
#ifdef _WIN32
    return {toWide(windowsPath(utf8)).data()};
#else
    return {std::u8string(utf8.begin(), utf8.end())};
#endif
}

static constexpr char EXCEPTION_ERR_MSG[] =
    ". It does not have to be! Please contact application support team for more information.";

#define LTRACE2(level, msg)                              \
    {                                                    \
        if (diagReport::active)                          \
        {                                                \
            std::ostringstream ltrace_;                  \
            ltrace_ << msg;                              \
            diagReport::partial((level), ltrace_.str()); \
        }                                                \
        else                                             \
        {                                                \
            if ((level) <= LT_WARN)                      \
                cerr << msg;                             \
            else if ((level) == LT_INFO)                 \
                cout << msg;                             \
            if ((level) <= LT_INFO)                      \
                sLastMsg = true;                         \
        }                                                \
    }
// An option the command line does not know, given before a source or a meta file, was taken as the name of the meta
// file ("Error opening file --foo=1: ...") or listed as a file that does not exist: it is said to be an option.
// ** THE MESSAGE SAYS HOW TO NAME A FILE THAT BEGINS WITH "-". ** "tsMuxeR film.meta -film.ts" is refused as an
// option, and nothing said how such an output is named. A name with one "-" in front gets the way in the same line.
// ** "-" ALONE IS NO NAME EITHER. ** "tsMuxeR film.meta -" made a demux folder named "-" and said "Demux complete.",
// where "-" stands for the standard output in many programs. It is refused, unless a file or folder of that name is
// there. --make-sample and --bdmv-to-iso take the same rule: the first refused every word that begins with "-", an
// existing file too, the second took an unknown one as the name of its folder or image.
static std::string unknownOptionError(const std::string& arg, const std::string& after)
{
    std::error_code ec;
    if (arg.empty() || arg[0] != '-' || std::filesystem::exists(fsPath(arg), ec))
        return {};
    const std::string way = " A file or folder whose name begins with \"-\" is given with ./ in front: ./" + arg + ".";
    if (arg == "-")
        return "\"-\" names no file or folder here: tsMuxeR does not read the standard input or write the standard "
               "output." +
               way;
    return "Unknown option " + arg + after + (arg[1] != '-' ? way : std::string());
}

static void refuseUnknownOption(const std::string& arg)
{
    if (const std::string error = unknownOptionError(arg,
                                                     ". tsMuxeR --help lists the options of the command line; the "
                                                     "options of a mux go on the MUXOPT line of the meta file.");
        !error.empty())
        THROW(ERR_USAGE, error)
}

// A meta file saved in UTF-16, as some editors save text, was refused as "Invalid codec format" with the raw bytes of
// its first line, and a folder given as the meta file was read as an empty one and said "No tracks selected". Both are
// said as what they are, before anything reads the file.
// ** A TEXT SUBTITLE FILE IS NO META FILE. ** It has no zero byte, so it is not taken for a source (isSourceNotMeta),
// and "tsMuxeR subs.srt out.mkv" was refused as "Invalid codec format: 1", its first line read as a track. A file
// named as the text subtitles tsMuxeR reads is said to be one, with where it goes.
static void refuseUnreadableMeta(const std::string& metaFileName)
{
    std::error_code ec;
    if (std::filesystem::is_directory(fsPath(metaFileName), ec))
        THROW(ERR_USAGE, metaFileName << " is a folder, not a meta file.")
    if (const std::string ext = strToLowerCase(extractFileExt(metaFileName));
        ext == "srt" || ext == "vtt" || ext == "ass" || ext == "ssa")
        THROW(ERR_USAGE, metaFileName << " is a text subtitle file, not a meta file. Subtitles go on a line of a meta "
                                         "file, beside the video they belong to: tsMuxeR "
                                      << metaFileName << " lists the track.")
    File file;
    uint8_t bom[2] = {};
    if (!file.open(metaFileName.c_str(), File::ofRead) || file.read(bom, 2) != 2)
        return;  // said as before by the reader of the meta file
    if ((bom[0] == 0xFF && bom[1] == 0xFE) || (bom[0] == 0xFE && bom[1] == 0xFF))
        THROW(ERR_USAGE, "The meta file " << metaFileName
                                          << " is saved in UTF-16. tsMuxeR reads meta files in UTF-8: save it as "
                                             "UTF-8.")
}

// ** A SOURCE IN PLACE OF A META FILE. ** A mux takes a meta file and an output, and a script that had only a source
// had to write the meta file itself; only the window turned a listing into one. Given a source as the first argument,
// tsMuxeR 3.1.0 read its bytes as the lines of a meta file and did not come back (a transport stream of 36 MB ran for
// minutes without a word). A file that is no text is now taken as the source: its tracks are listed, and a meta file
// of every track tsMuxeR reads is made for the run, as the window writes it, and shown.
//
// Whether the first argument is such a source: a file with a zero byte in its first 4 KB, which no meta file has.
static bool isSourceNotMeta(const std::string& name)
{
    std::error_code ec;
    if (std::filesystem::is_directory(fsPath(name), ec))
        return false;
    File file;
    uint8_t head[4096];
    if (!file.open(name.c_str(), File::ofRead))
        return false;
    const int got = file.read(head, sizeof(head));
    // A meta file saved in UTF-16 has a zero byte in every ASCII character, and was taken for a source, where 3.0.0
    // refused it with the advice to save it as UTF-8 (refuseUnreadableMeta). Its byte order mark followed by text
    // marks it, so it goes on to that refusal; a source that happens to start with FF FE is followed by no such text.
    const auto text = [](const uint8_t c) { return c == '\t' || c == '\r' || c == '\n' || (c >= 0x20 && c < 0x7F); };
    if (got >= 6 &&
        ((head[0] == 0xFF && head[1] == 0xFE && text(head[2]) && head[3] == 0 && text(head[4]) && head[5] == 0) ||
         (head[0] == 0xFE && head[1] == 0xFF && head[2] == 0 && text(head[3]) && head[4] == 0 && text(head[5]))))
        return false;
    return got > 0 && std::find(head, head + got, 0) != head + got;
}

// ** A META FILE GIVEN ALONE IS SAID TO BE ONE. ** "tsMuxeR film.meta" listed it as a source, and so did "tsMuxeR
// film.meta --report=r.ts", whose report option is taken out wherever it stands: "Can't detect stream type", at exit
// code 0. A text file whose first line is a MUXOPT line or a track line is a meta file, and it is said how one is
// muxed.
static void refuseMetaListed(const std::string& name)
{
    File file;
    char head[4096];
    if (isSourceNotMeta(name) || !file.open(name.c_str(), File::ofRead))
        return;
    const int got = file.read(head, sizeof(head));
    std::string text(head, got > 0 ? static_cast<size_t>(got) : 0);
    if (strStartWith(text, "\xEF\xBB\xBF"))
        text.erase(0, 3);
    for (const std::string& raw : splitStr(text.c_str(), '\n'))
    {
        const std::string line = trimStr(raw);
        if (line.empty() || line[0] == '#')
            continue;
        if (strStartWith(line, "MUXOPT") || (line.size() > 2 && (line[0] == 'V' || line[0] == 'A' || line[0] == 'S') &&
                                             line[1] == '_' && line.find(',') != std::string::npos))
            THROW(ERR_USAGE, name << " is a meta file, not a source: tsMuxeR " << name << " <output> muxes it, and "
                                  << "tsMuxeR --scan " << name << " <output> checks the job without writing.")
        return;
    }
}

// ** --languages=<list>: THE TRACKS OF THE LANGUAGES WANTED. ** A source given in place of the meta file was muxed with
// every track, so a film with twelve dubs and thirty subtitle tracks came out with all of them, and a batch of such
// files could only be thinned out by a meta file for each. With --languages=deu,eng only the sound and subtitle
// tracks of those languages are taken. An entry is a language as tsMuxeR lists it (deu), a language tag as the file
// gives it (fr-CA, or fr for every French track), or a word of the track's name (VFQ), so the dubs of one language
// can be told apart. The video is always taken, and so is a track that names no language: it cannot be judged.
static std::vector<std::string> g_takeLanguages;

static bool languageWanted(const CheckStreamRez& stream)
{
    if (g_takeLanguages.empty() || stream.codecInfo.programName.empty() || stream.codecInfo.programName[0] == 'V')
        return true;
    const std::string lang = strToLowerCase(stream.lang);
    const std::string tag = strToLowerCase(stream.langTag);
    if ((lang.empty() || lang == "und") && (tag.empty() || tag == "und"))
        return true;
    const std::string name = " " + strToLowerCase(stream.name) + " ";
    for (const std::string& entry : g_takeLanguages)
    {
        if (entry == lang || entry == tag)
            return true;
        // fr takes fr-CA and fr-FR; the code of the language a tag stands for is taken as well (fr for fra)
        if (!tag.empty() && tag.size() > entry.size() && tag.compare(0, entry.size(), entry) == 0 &&
            tag[entry.size()] == '-')
            return true;
        // a tag with a region (fr-CA) takes only that tag where the track has one: the other French track is fr-FR
        // ** EITHER FORM OF THE CODE, HOWEVER THE TRACK IS LISTED. ** The language an entry stands for was compared
        // with the code of the track as it is listed. A track listed as ger, with --lang-codes=bibliographic or as
        // the source has it with --lang-codes=source, was not taken by de or deu, which the window's "Languages to
        // take" takes. The two are compared in one form now.
        if ((entry.find('-') == std::string::npos || tag.empty()) && !lang.empty() &&
            iso639FromBcp47(entry) == toIso639_2T(lang))
            return true;
        // a word of the name: VFQ in a name such as "Francais VFQ 5.1"
        std::string spaced = name;
        for (char& c : spaced)
            if (!isalnum(static_cast<unsigned char>(c)) && static_cast<unsigned char>(c) < 0x80)
                c = ' ';
        if (entry.size() >= 2 && spaced.find(" " + entry + " ") != std::string::npos)
            return true;
    }
    return false;
}

static DetectStreamRez listingOfPlaylist(const std::string& playlist);

// The meta file for a mux of every track of `source` that tsMuxeR reads, to an output of the kind its name says;
// playlistPlayed is the --playlist-clips of the command line
static std::string metaFromSource(const std::string& source, const std::string& output, const bool playlistPlayed)
{
    const std::string ext = strToUpperCase(extractFileExt(output));
    static const char* const kinds[] = {"TS", "M2TS", "MTS", "M2T", "MKV", "MKA", "MKS", "WEBM"};
    if (std::find(std::begin(kinds), std::end(kinds), ext) == std::end(kinds))
        THROW(ERR_USAGE, source << " is a source, not a meta file. A source in its place is muxed with all its "
                                << "tracks to an output named .ts, .m2ts or .mkv; for a disc, a demux or a choice of "
                                << "tracks write a meta file. tsMuxeR " << source << " lists the tracks.")
    if (strEndWith(strToLowerCase(source), ".iso"))
        THROW(ERR_USAGE, source << " is a disc image. Name its title in a meta file, for example: V_MPEG4/ISO/AVC, \""
                                << source << "\", title=main. tsMuxeR " << source << " lists the titles.")
    // ** A PLAYLIST IN PLACE OF THE META FILE. ** The tracks of a playlist are those of its clips, and its lines name
    // the playlist with the track of the clip. It was read as a stream file of its own: the bytes of the playlist
    // were taken for some sound, the line had no track, and the mux ended with "need track parameter".
    const std::string sourceExt = strToLowerCase(extractFileExt(source));
    // ** THE LOOK AT THE SOURCE SAYS NO PAUSE OF THE SOUND. ** A mux is made of the source, and the look at a transport
    // stream said the pauses of the sound of its tracks before the mux said them again: the first pause of a track
    // stood there twice. The look of a mux job leaves them to the mux, and it is a mux job's look while a METADemuxer
    // exists (DetectStreamReader): none existed here yet, so one is held while the source is looked at.
    const METADemuxer muxJobLook(readManager);
    DetectStreamRez listing = sourceExt == "mpls" || sourceExt == "mpl"
                                  ? listingOfPlaylist(source)
                                  : METADemuxer::DetectStreamReader(readManager, source, true);
    if (listing.streams.empty() && !listing.noTracksReason.empty())
        THROW(ERR_SOURCE, listing.noTracksReason)
    std::string meta = "MUXOPT --no-pcr-on-video-pid --new-audio-pes --vbr --vbv-len=500";
    // ** --playlist-clips GOES ON THE LINE. ** A mux takes it from its MUXOPT line, and the line made here had none:
    // "tsMuxeR --playlist-clips=whole 00000.mpls out.mkv" muxed only the parts the playlist plays, without a word,
    // where the listing of the same playlist took the option. It is written on the line when it is not the default.
    if ((sourceExt == "mpls" || sourceExt == "mpl") && playlistPlayed != PLAYLIST_CLIPS_PLAYED_BY_DEFAULT)
        meta += playlistPlayed ? " --playlist-clips=played" : " --playlist-clips=whole";
    meta += "\n";
    int tracks = 0;
    // ** A TRACK THE OUTPUT CANNOT CARRY IS LEFT OUT. ** VP8, VP9, Vorbis, FLAC, ALAC, MPEG-4 ASP, ProRes and WavPack
    // have no form in a transport stream (MuxerManager::checkMatroskaOnlyCodecs): a source of such a track beside its
    // film was refused whole for a .ts or .m2ts output, where the meta file is made to take every track that output
    // can have. It is left out and said; a Matroska output takes it. Not the film itself: where all its video, or all
    // its sound, is of such a codec, the job is refused as before, with what can be done.
    // ** ARIB CAPTIONS TOO. ** They go into a Matroska file only, and a source of a recording with them was refused
    // whole for a .ts or .m2ts output ("ARIB captions can only go into a Matroska file"): they are left out and said.
    // The same for a .webm output, which has no form for them either.
    const bool matroskaOut = ext == "MKV" || ext == "MKA" || ext == "MKS" || ext == "WEBM";
    const auto onlyInMatroska = [&](const CheckStreamRez& stream)
    {
        const std::string& name = stream.codecInfo.programName;
        if (name == aribCodecInfo.programName)
            return !matroskaOut || ext == "WEBM";
        return !matroskaOut && (name == vp8CodecInfo.programName || name == vp9CodecInfo.programName ||
                                name == vorbisCodecInfo.programName || name == flacCodecInfo.programName ||
                                name == alacCodecInfo.programName || name == mpeg4AspCodecInfo.programName ||
                                name == proresCodecInfo.programName || name == wavpackCodecInfo.programName);
    };
    // ** A TRACK THAT CANNOT BE READ IS LEFT OUT TOO. ** AAC that an ADTS header cannot describe (7.1 from ffmpeg and
    // others, aac.h adtsProblem) is refused on a meta line, with convert= on that line as the way out. Here there is no
    // line: `tsMuxeR film.mkv out.mkv` and the jobs of "Add a folder..." stopped at such a track with that advice. The
    // track is left out and said, as one the output cannot carry; where it is all the sound of the source, the job is
    // refused with what can be done here.
    const auto whyLeftOut = [](const CheckStreamRez& stream)
    {
        std::string why = stream.leftOut;
        if (const size_t at = why.find(AACCodec::ADTS_WAY_OUT); at != std::string::npos)
            why.erase(at);  // the way out that names the line of a meta file
        return why;
    };
    {
        int video = 0, videoOnly = 0, sound = 0, soundOnly = 0, soundUnread = 0;
        std::string unreadWhy;
        for (const CheckStreamRez& stream : listing.streams)
        {
            if (stream.codecInfo.programName.empty() || stream.unused)
                continue;
            const char kind = stream.codecInfo.programName[0];
            if (kind == 'V')
                ++video, videoOnly += onlyInMatroska(stream);
            else if (kind == 'A')
            {
                ++sound;
                if (!stream.leftOut.empty())
                {
                    ++soundUnread;
                    if (unreadWhy.empty())
                        unreadWhy = whyLeftOut(stream);
                }
                else
                    soundOnly += onlyInMatroska(stream);
            }
        }
        if (sound > 0 && soundUnread > 0 && soundOnly + soundUnread == sound)
            THROW(ERR_USAGE, "The sound of " << source << " cannot be muxed as it is: " << unreadWhy
                                             << ". Write a meta file with convert=lpcm or convert=ac3 (up to 5.1) on "
                                             << "its sound line (by your ffmpeg, see --ffmpeg).")
        if (video > 0 && videoOnly == video)
            THROW(ERR_USAGE, "The video of " << source << " can only be muxed into a Matroska file (.mkv); a "
                                             << "transport stream has no form for it. Name the output .mkv.")
        if (sound > 0 && soundOnly == sound)
            THROW(ERR_USAGE, "The sound of " << source << " can only be muxed into a Matroska file (.mkv); a "
                                             << "transport stream has no form for it. Name the output .mkv, or write "
                                             << "a meta file with convert=ac3 or convert=lpcm on its sound line (by "
                                             << "your ffmpeg, see --ffmpeg).")
    }
    // ** A TEXT SUBTITLE GETS WHAT IT NEEDS ON ITS LINE. ** A Matroska output keeps it as text (keep-text, as the
    // window does); a transport stream draws it as pictures, at the size and frame rate of the first video of the
    // source, which its listing gives ("Resolution: 1280:720p  Frame rate: 24"). Its line had neither, and every source
    // with a text subtitle ended with exit code 2 before anything was written (#72). Without a video to draw it for,
    // it is left out of a transport stream and said.
    std::string drawFor;
    bool videoThere = false;  // a video the output takes, whether or not its size and rate are known
    for (const CheckStreamRez& stream : listing.streams)
    {
        if (stream.codecInfo.programName.empty() || stream.unused || stream.codecInfo.programName[0] != 'V' ||
            onlyInMatroska(stream))
            continue;
        videoThere = true;
        const std::string& d = stream.streamDescr;
        const size_t r = d.find("Resolution: ");
        const size_t f = d.find("Frame rate: ");
        if (r == std::string::npos || f == std::string::npos)
            break;
        int width = 0, height = 0;
        double rate = 0.0;
        // 1280:720p, and AV1 writes 1920x1080 (av1StreamReader.cpp)
        if (sscanf(d.c_str() + r + 12, "%d%*[:x]%d", &width, &height) == 2 &&
            sscanf(d.c_str() + f + 12, "%lf", &rate) == 1 && width > 0 && height > 0 && rate > 0.0)
        {
            std::string rateText = d.substr(f + 12);
            rateText = rateText.substr(0, rateText.find_first_not_of("0123456789."));
            drawFor = ", video-width=" + std::to_string(width) + ", video-height=" + std::to_string(height) +
                      ", fps=" + rateText;
        }
        break;
    }
    // --languages: when no sound track is of a language wanted, the sound is all taken, as a film without sound is
    // not what was asked for; a track the output cannot carry is no sound of the film here
    bool soundWanted = false;
    for (const CheckStreamRez& stream : listing.streams)
        soundWanted |= !stream.codecInfo.programName.empty() && stream.codecInfo.programName[0] == 'A' &&
                       !stream.unused && !onlyInMatroska(stream) && stream.leftOut.empty() && languageWanted(stream);
    if (!g_takeLanguages.empty() && !soundWanted)
        LTRACE(LT_WARN, 2,
               "Warning: no sound track of " << source << " is of a language of --languages, so every "
                                             << "sound track is taken.");
    for (const CheckStreamRez& stream : listing.streams)
    {
        if (!stream.codecInfo.programName.empty() && stream.unused)
        {
            LTRACE(LT_INFO, 2,
                   "Track " << stream.trackID << " of the clip is left out: the playlist does not play it.");
            continue;
        }
        if (stream.codecInfo.programName.empty() || stream.unused)
        {
            LTRACE(LT_INFO, 2, "Track " << stream.trackID << " of the source is left out: tsMuxeR does not read it.");
            continue;
        }
        if (!stream.leftOut.empty())  // (see above)
        {
            LTRACE(LT_INFO, 2,
                   "Track " << stream.trackID << " (" << stream.codecInfo.displayName
                            << ") is left out: " << whyLeftOut(stream)
                            << ". A meta file with convert=lpcm or convert=ac3 on its line converts it (by your "
                            << "ffmpeg, see --ffmpeg).");
            continue;
        }
        if (onlyInMatroska(stream))  // (see above)
        {
            LTRACE(LT_INFO, 2,
                   "Track " << stream.trackID << " (" << stream.codecInfo.displayName
                            << ") is left out: it can only be muxed into a Matroska file (.mkv).");
            continue;
        }
        if (!languageWanted(stream) && (soundWanted || stream.codecInfo.programName[0] != 'A'))
        {
            LTRACE(LT_INFO, 2,
                   "Track " << stream.trackID << " (" << (stream.lang.empty() ? "und" : stream.lang)
                            << ") is left out: its language is not in --languages.");
            continue;
        }
        const bool text = stream.codecInfo.codecID == CODEC_S_SRT;
        if (text && !matroskaOut && drawFor.empty())
        {
            LTRACE(LT_INFO, 2,
                   "Track " << stream.trackID << " (text subtitles) is left out: a transport stream draws them as "
                            << "pictures, at the size and frame rate of a video, and "
                            << (videoThere ? "those of the video of the source are not known" : "the source has none")
                            << ". A Matroska output (.mkv) keeps them as text.");
            continue;
        }
#ifndef _WIN32
        // Here a text subtitle is drawn only with a font named on its line (textSubtitlesRenderFT.cpp: Windows draws
        // with one of its own choosing), and a source in place of the meta file has no line to name it on
        if (text && !matroskaOut)
        {
            LTRACE(LT_INFO, 2,
                   "Track " << stream.trackID << " (text subtitles) is left out: a transport stream draws them as "
                            << "pictures, and here that needs a font named on the line (font-name=), so a meta "
                            << "file is needed for them. A Matroska output (.mkv) keeps them as text.");
            continue;
        }
#endif
        std::string line = stream.codecInfo.programName + ", \"" + source + "\"";
        if (stream.trackID != 0)
            line += ", track=" + std::to_string(stream.trackID);
        if (stream.multiSubStream)
            line += ", subTrack=" + std::to_string(stream.subTrack != 0 ? stream.subTrack
                                                   : stream.codecInfo.codecID == CODEC_V_MPEG4_H264_DEP ? 1
                                                                                                        : 2);
        // The language as the source tags it: lang= with three letters replaced the source's BCP 47 tag, so a track
        // tagged fr-CA came out of `tsMuxeR film.mkv out.mkv` (and of the jobs of "Add a folder...") as fre without
        // it, where a meta file of the window keeps it. lang= takes the tag and writes both. Only a tag that names a
        // language tsMuxeR knows: any other would refuse the job, so the three letters go on as before.
        const auto tagShape = [](const std::string& t)
        {
            return !t.empty() && t.size() <= 35 &&
                   std::all_of(
                       t.begin(), t.end(), [](const char c)
                       { return c == '-' || (c >= '0' && c <= '9') || ((c | 0x20) >= 'a' && (c | 0x20) <= 'z'); });
        };
        if (!stream.langTag.empty() && stream.langTag != "und" && tagShape(stream.langTag) &&
            !iso639FromBcp47(stream.langTag).empty())
            line += ", lang=" + stream.langTag;
        else if (!stream.lang.empty() && stream.lang != "und")
            line += ", lang=" + stream.lang;
        if (stream.codecInfo.programName[0] == 'A' && stream.delay != 0)
            line += ", timeshift=" + std::to_string(stream.delay) + "ms";
        if (stream.isSecondary)
            line += ", secondary";
        if (text)
            line += matroskaOut ? ", keep-text" : drawFor;
        meta += line + "\n";
        ++tracks;
    }
    if (tracks == 0)
        THROW(ERR_SOURCE, "tsMuxeR reads no track of " << source << ", so there is nothing to mux.")
    return meta;
}

DiskType checkBluRayMux(const char* metaFileName, int& autoChapterLen, vector<double>& customChaptersList,
                        vector<AVChapter>& chapterInfo, int& firstMplsOffset, int& firstM2tsOffset, bool& insertBlankPL,
                        int& blankNum, bool& stereoMode, std::string& isoDiskLabel, bool& demux, bool& numbersGiven)
{
    autoChapterLen = 0;
    demux = false;
    stereoMode = false;
    bool fromChapterFile = false;
    TextFile file(metaFileName, File::ofRead);
    string str;
    file.readLine(str);
    DiskType result = DiskType::NONE;
    while (str.length() > 0)
    {
        // A MUXOPT line written with spaces or tabs in front lost every option on it without a word: this test and
        // MuxerManager's looked at the raw line, while the track reader trims it and then skips it as MUXOPT.
        if (strStartWith(str.substr((std::min)(str.find_first_not_of(" 	"), str.size())), "MUXOPT"))
        {
            vector<string> params = splitQuotedStr(MuxerManager::muxOptLine(str).c_str(), ' ');
            std::string previous;  // the option before, when it had a value
            for (const auto& param : params)
            {
                vector<string> paramPair = splitOption(trimStr(param));
                if (paramPair.empty())
                    continue;
                // Digits standing alone after an option with a value are the rest of that value, written with spaces:
                // --layer-break-lbn=12 219 392 was read as sector 12, and 219 and 392 were ignored as unknown options
                // with a warning (LBN spaces)
                if (!previous.empty() && paramPair.size() == 1 &&
                    paramPair[0].find_first_not_of("0123456789") == std::string::npos)
                    THROW(ERR_USAGE, previous << " is followed by " << paramPair[0]
                                              << " on the MUXOPT line: a value is written without spaces, such as "
                                                 "--layer-break-lbn=12219392.")
                // A time after --custom-chapters is the rest of its list, written with a space after a semicolon:
                // --custom-chapters=00:00:01.000; 00:00:03.000 lost the second chapter, with a warning about an
                // unknown option only
                if (strStartWith(previous, "--custom-chapters") && paramPair.size() == 1 &&
                    paramPair[0].find_first_not_of("0123456789:.;") == std::string::npos)
                    THROW(ERR_USAGE, previous << " is followed by " << paramPair[0]
                                              << " on the MUXOPT line: write the chapter times without spaces, such "
                                                 "as --custom-chapters=00:00:01.000;00:00:03.000, or put the list "
                                                 "in quotes.")
                previous = paramPair.size() > 1 ? trimStr(param) : std::string();
                // ** A NUMBER IS READ WHOLE OR REFUSED. ** These were read up to their first other character, so
                // --start-time=10s was 10 ticks of 45 kHz, --vbv-len=0.5s was 0, --extra-iso-space=64K was 64 and -50
                // stayed -50, and --auto-chapters=5,5 was 5, each without a word. They are checked here, before
                // anything is written; the muxers read them as before.
                if (paramPair.size() > 1)
                {
                    const std::string v = trimStr(paramPair[1]);
                    const bool digits = !v.empty() && v.find_first_not_of("0123456789") == std::string::npos;
                    if (paramPair[0] == "--start-time" && v.find(':') == std::string::npos && !digits)
                        THROW(ERR_USAGE, "--start-time=" << v
                                                         << " is neither a number of 45 kHz ticks nor a time written "
                                                            "hh:mm:ss.zzz, such as --start-time=00:10:00.")
                    // A clock time is read as a chapter time is, minutes and seconds below 60: 99:99:99 was taken as
                    // 100:40:39 and 00:00:10s as 10 s. Ticks beyond 15 digits did not fit when doubled to 90 kHz.
                    // A wrong time here, and in --custom-chapters, is a fault of the meta file and ends with exit code
                    // 1, as a wrong value of the line does; it ended with 2, the code of a source that cannot be read.
                    if (paramPair[0] == "--start-time" && v.find(':') != std::string::npos)
                        chapterTimeToSeconds(v, "--start-time", ERR_USAGE);
                    if (paramPair[0] == "--start-time" && digits && v.size() > 15)
                        THROW(ERR_USAGE, "--start-time=" << v << " is past the clock's limit of about 26.5 hours.")
                    // The numbers of a disc's files as well: --mplsOffset=5abc was read as 5, --m2tsOffset=1e3 as 1
                    // and 0x10 as 0, without a word
                    if ((paramPair[0] == "--vbv-len" || paramPair[0] == "--extra-iso-space" ||
                         paramPair[0] == "--auto-chapters" || paramPair[0] == "--mplsOffset" ||
                         paramPair[0] == "--m2tsOffset" || paramPair[0] == "--blankOffset") &&
                        !digits)
                        THROW(ERR_USAGE, paramPair[0]
                                             << "=" << v
                                             << " is not a whole number of 0 or more. Write digits alone, such as "
                                             << (paramPair[0] == "--vbv-len"           ? "--vbv-len=500 (ms)"
                                                 : paramPair[0] == "--extra-iso-space" ? "--extra-iso-space=64"
                                                 : paramPair[0] == "--auto-chapters"   ? "--auto-chapters=5"
                                                 : paramPair[0] == "--m2tsOffset"      ? "--m2tsOffset=100"
                                                                                       : paramPair[0] + "=5")
                                             << ".")
                    // strtol held a larger --vbv-len at 2147483647 ms without a word
                    if (paramPair[0] == "--vbv-len" && (v.size() > 10 || strtoll(v.c_str(), nullptr, 10) > INT_MAX))
                        THROW(ERR_USAGE, "--vbv-len=" << v << " is too large: the most is 2147483647 (ms).")
                    if (paramPair[0] == "--extra-iso-space")
                        if (const std::string why = IsoWriter::tooManyExtraBlocks(
                                v.size() > 18 ? INT64_MAX : strtoll(v.c_str(), nullptr, 10));
                            !why.empty())
                            THROW(ERR_USAGE, why)
                }
                // ** AN OPTION WRITTEN WITH A SPACE INSTEAD OF AN EQUALS SIGN READ PAST THE END OF THE
                // VECTOR. ** splitStr on "--auto-chapters" alone yields one element, and every branch
                // below reached for the second. That is undefined behaviour, so it crashed on some
                // options and quietly read rubbish on others; three of these segfaulted outright.
                // --custom-chapters, in this same block, always had the guard, and --cut-start already
                // words the refusal, so both the shape and the sentence are the ones already here.
                if (paramPair[0] == "--auto-chapters")
                {
                    if (paramPair.size() < 2)
                        THROW(ERR_USAGE, "Missing value for " << paramPair[0])
                    // Minutes between chapters. A negative value put chapters before the start of the
                    // film, and from about 35.8 million minutes on the seconds no longer fitted. Every
                    // value longer than a playlist can last (its times are 32-bit counts of 1/45,000 s,
                    // about 26.5 hours) gives the same single chapter, so the largest ones are held at
                    // the most the seconds can take.
                    const int64_t minutes = strToInt64(paramPair[1].c_str());
                    if (minutes < 0)
                        THROW(ERR_USAGE,
                              "The value of --auto-chapters is a number of minutes, 0 or more, not " << paramPair[1])
                    autoChapterLen = static_cast<int>(std::min<int64_t>(minutes, INT_MAX / 60) * 60);
                }
                else if (paramPair[0] == "--custom-chapters" && paramPair.size() > 1)
                {
                    // A list in quotes, which may have spaces after its semicolons, was read with the quotes as part
                    // of its first and last times, and refused showing them
                    vector<string> chapList = splitStr(unquoteStr(trimStr(paramPair[1])).c_str(), ';');
                    // An empty place between two semicolons is no chapter: it was read as a chapter at 0:00
                    for (const string& chap : chapList)
                        if (!trimStr(chap).empty())
                            customChaptersList.push_back(
                                chapterTimeToSeconds(trimStr(chap), "--custom-chapters", ERR_USAGE));
                }
                else if (paramPair[0] == "--chapters-file")
                {
                    if (paramPair.size() < 2)
                        THROW(ERR_USAGE, "Missing value for " << paramPair[0])
                    // A list in a meta line is times only. A file carries the names as well, so the
                    // chapters are kept whole here and the times are taken from them, rather than
                    // the other way round. A second file replaced the first without a word: one is taken.
                    if (fromChapterFile)
                        THROW(ERR_USAGE, "--chapters-file is given more than once. Give one chapter file.")
                    chapterInfo = readChapterFile(unquoteStr(paramPair[1]));
                    fromChapterFile = true;
                }
                else if (paramPair[0] == "--mplsOffset")
                {
                    if (paramPair.size() < 2)
                        THROW(ERR_USAGE, "Missing value for " << paramPair[0])
                    firstMplsOffset = strToInt32(paramPair[1].c_str());
                    numbersGiven = true;
                    if (firstMplsOffset < 0 || firstMplsOffset > 1999)
                        THROW(ERR_USAGE,
                              "The playlist number of --mplsOffset must be 0 to 1999, not " << firstMplsOffset)
                }
                else if (paramPair[0] == "--blankOffset")
                {
                    if (paramPair.size() < 2)
                        THROW(ERR_USAGE, "Missing value for " << paramPair[0])
                    blankNum = strToInt32(paramPair[1].c_str());
                    if (blankNum < 0 || blankNum > 1999)
                        THROW(ERR_USAGE,
                              "The blank playlist number of --blankOffset must be 0 to 1999, not " << blankNum)
                }
                else if (paramPair[0] == "--m2tsOffset")
                {
                    if (paramPair.size() < 2)
                        THROW(ERR_USAGE, "Missing value for " << paramPair[0])
                    firstM2tsOffset = strToInt32(paramPair[1].c_str());
                    numbersGiven = true;
                    if (firstM2tsOffset < 0 || firstM2tsOffset > 99999)
                        THROW(ERR_USAGE, "The clip number of --m2tsOffset must be 0 to 99999, not " << firstM2tsOffset)
                }
                else if (paramPair[0] == "--insertBlankPL")
                    insertBlankPL = true;
                else if (paramPair[0] == "--label")
                {
                    if (paramPair.size() < 2)
                        THROW(ERR_USAGE, "Missing value for " << paramPair[0])
                    // The whole text after the first '=': a label with '=' in it ("Rock=Roll") was cut to "Rock".
                    const std::string whole = trimStr(param);
                    isoDiskLabel = whole.substr(whole.find('=') + 1);
                }
                else if (paramPair[0] == "--demux")
                    demux = true;

                // Every MUXOPT line counts, as it does for the muxers: a line without a disc option keeps the disc a
                // line before it asked for. Only the last line decided, so --blu-ray on the first of two lines wrote
                // no image and reported success, or a demux folder where a disc folder was asked for. The options are
                // taken as the muxers read them: the disc was looked for in the text of the line, so a label holding
                // "--avchd" next to --blu-ray was refused as both discs, and --label="no --blu-ray here"
                // alone made a Blu-ray disc.
                const DiskType optionType = paramPair[0] == "--blu-ray" || paramPair[0] == "--blu-ray-v3"
                                                ? DiskType::BLURAY
                                            : paramPair[0] == "--avchd" ? DiskType::AVCHD
                                                                        : DiskType::NONE;
                if (paramPair[0] == "--blu-ray-v3")
                    V3_flags |= HDMV_V3;
                if (optionType != DiskType::NONE)
                {
                    if (result != DiskType::NONE && result != optionType)
                        THROW(ERR_USAGE,
                              "The MUXOPT lines ask for both a Blu-ray disc and an AVCHD disc. Give one "
                              "of --blu-ray and --avchd.")
                    result = optionType;
                }
            }
        }
        else if (strStartWith(str, "V_MPEG4/ISO/MVC"))
            stereoMode = true;

        file.readLine(str);
    }

    // ** ONE LIST OF CHAPTERS, IN TIME ORDER, WHATEVER ORDER THE OPTIONS AND THE FILE GAVE. ** --chapters-file
    // replaced the --custom-chapters before it on the line and was added to by those after it, so the two orders gave
    // two results; and a chapter file is keyed by its chapter numbers, so a file whose numbers were not in time order,
    // or a typed list out of order, put marks on a disc out of order and twice at one time. The chapters of the file
    // and the typed times are now one list, sorted by time, with one chapter at each time (the first given, a named
    // one before a typed one).
    if (fromChapterFile)
    {
        for (const double t : customChaptersList) chapterInfo.emplace_back(llround(t * 1e9), std::string());
        std::stable_sort(chapterInfo.begin(), chapterInfo.end());
        chapterInfo.erase(std::unique(chapterInfo.begin(), chapterInfo.end(),
                                      [](const AVChapter& a, const AVChapter& b) { return a.start == b.start; }),
                          chapterInfo.end());
        customChaptersList.clear();
        for (const auto& chapter : chapterInfo) customChaptersList.push_back(static_cast<double>(chapter.start) / 1e9);
    }
    else
    {
        std::sort(customChaptersList.begin(), customChaptersList.end());
        customChaptersList.erase(std::unique(customChaptersList.begin(), customChaptersList.end()),
                                 customChaptersList.end());
    }
    // The blank playlist is written under its number twice: as a playlist and as the clip it plays. The same number as
    // the main playlist, or as the main title's first clip, replaced that file without a word (in an image, the blank
    // was added to it). Both are known now, before anything is written. A clip of a later part of a split is known
    // only after the mux, and is checked there (blankPlaylistClash). A 3D disc gets no blank playlist.
    if (result != DiskType::NONE && insertBlankPL && !stereoMode)
    {
        if (blankNum == firstMplsOffset)
            THROW(ERR_USAGE,
                  "The blank playlist (--blankOffset) and the main playlist (--mplsOffset) both have the number "
                      << strPadLeft(int32ToStr(blankNum), 5, '0')
                      << ", and the blank one would replace the main one. Give --blankOffset another number.")
        if (blankNum == firstM2tsOffset)
            THROW(ERR_USAGE,
                  "The blank playlist's clip (--blankOffset) and the first clip of the main title "
                  "(--m2tsOffset) both have the number "
                      << strPadLeft(int32ToStr(blankNum), 5, '0')
                      << ", and the blank one would replace it. Give --blankOffset a number that the main "
                         "title's clips do not use.")
    }
    return result;
}

// A Blu-ray playlist holds at most 999 marks. More were written into a buffer of fixed size at the end of the mux,
// which stopped there with "Bitstream exception", after all the work; 1000 were written in silence. They are counted
// before anything is written. A chapter past the end of the title gets no mark, and counted all the same, 1200
// chapters a second apart on a 5 s title were refused: when the sources state their length, only the chapters
// inside it count. A raw stream states none, and then every chapter given counts, as the message says.
// createMPLSFile refuses more than 999 marks as well, for a length that was stated wrong. A list with no time at 0 gets
// a mark at the start of the title as well (createMPLSFile), and it counts.
static void refuseTooManyMarks(MuxerManager& muxerManager, const vector<double>& chapters)
{
    constexpr size_t MAX_MARKS = 999;
    const size_t startMark = !chapters.empty() && chapters.front() > 0.0 ? 1 : 0;
    if (chapters.size() + startMark <= MAX_MARKS)
        return;
    const auto seconds = [](const int64_t pts) { return static_cast<double>(pts) / INTERNAL_PTS_FREQ; };
    const double stated = static_cast<double>(muxerManager.statedDurationNano()) / 1e9;
    const double start = muxerManager.getCutStart() > 0 ? seconds(muxerManager.getCutStart()) : 0.0;
    const double end = muxerManager.getCutEnd() > 0 ? seconds(muxerManager.getCutEnd()) : stated;
    if (end > start)
    {
        const auto inside = static_cast<size_t>(
            std::count_if(chapters.begin(), chapters.end(), [&](const double t) { return t <= end - start; }));
        if (inside + startMark > MAX_MARKS)
            THROW(ERR_USAGE,
                  "A Blu-ray playlist holds at most 999 chapter marks, and the chapters given within the "
                  "title are "
                      << inside + startMark << (startMark ? ", with the mark at its start" : "")
                      << ". Give fewer chapters.")
        return;
    }
    THROW(ERR_USAGE, "A Blu-ray playlist holds at most 999 chapter marks, and the chapters given are "
                         << chapters.size() + startMark
                         << (startMark ? ", with the mark at the start of the title" : "")
                         << ". The length of the title is not known before the mux, as its sources do not state it, "
                            "so chapters past its end count too. Give fewer chapters.")
}

// The blank playlist's clip takes the number of --blankOffset. A split gives the main title one clip a part, numbered
// on from --m2tsOffset, so a blank number that is one of them would replace that part. Checked before the blank is
// written; the rest of the disc is complete by then.
static void blankPlaylistClash(const TSMuxer& mainMuxer, const int blankNum)
{
    const int first = mainMuxer.getFirstFileNum();
    const int last = first + static_cast<int>(mainMuxer.splitFileCnt()) - 1;
    if (blankNum >= first && blankNum <= last)
        THROW(ERR_USAGE, "The blank playlist was not written: its clip number "
                             << strPadLeft(int32ToStr(blankNum), 5, '0')
                             << " (--blankOffset) is one of the main title's clips, "
                             << strPadLeft(int32ToStr(first), 5, '0') << " to " << strPadLeft(int32ToStr(last), 5, '0')
                             << ", and would have replaced it. The rest of the disc is complete. Give --blankOffset a "
                                "number outside that range.")
}

// A clip of a playlist after the first: the media file to probe and its clip info.
struct LaterClip
{
    std::string media;
    std::string clipInfo;
    bool chosen = false;  // the clip of the play item whose STN table describes the playlist (chosenStnItem)
};

// A playlist may open with a clip that does not carry every stream: a short logo without the film's audio, for one.
// The playlist declares the rest and later clips carry them, so a stream the first clip lacks is listed from the
// first later clip that has it. It used to be left out of the listing, and the window could not offer it at all.
// A later clip is read only when its clip info lists a stream still missing, or has no clip info that can be read;
// one that cannot be read adds nothing. The rows keep the order a single clip gives: video first, then the rest,
// each by track ID.
static void addTracksFromLaterClips(vector<CheckStreamRez>& streams, const MPLSParser& mpls, const string& firstClip,
                                    const vector<LaterClip>& laterClips)
{
    std::set<int> wanted;
    for (const MPLSStreamInfo& si : mpls.m_streamInfo)
        if (si.type != 2 && si.streamPID != 0)  // a type 2 entry lives in a sub path clip, not in the play item's
            wanted.insert(si.streamPID);
    for (const CheckStreamRez& s : streams) wanted.erase(s.trackID);
    if (wanted.empty())
        return;

    std::set<string> probed{firstClip};
    for (const LaterClip& clip : laterClips)
    {
        if (wanted.empty())
            break;
        if (!probed.insert(clip.media).second)
            continue;
        CLPIParser clpi;
        if (clpi.parse(clip.clipInfo.c_str()) &&
            std::none_of(wanted.begin(), wanted.end(), [&](const int pid) { return clpi.m_streamInfo.count(pid) > 0; }))
            continue;
        DetectStreamRez later;
        try
        {
            later = METADemuxer::DetectStreamReader(readManager, clip.media, false);
        }
        catch (...)
        {
            continue;
        }
        std::set<int> found;
        for (const CheckStreamRez& s : later.streams)
            if (wanted.count(s.trackID))
            {
                streams.push_back(s);
                found.insert(s.trackID);
            }
        for (const int pid : found) wanted.erase(pid);
    }
    std::stable_sort(streams.begin(), streams.end(),
                     [](const CheckStreamRez& a, const CheckStreamRez& b)
                     {
                         const bool videoA = strStartWith(a.codecInfo.programName, "V_");
                         const bool videoB = strStartWith(b.codecInfo.programName, "V_");
                         if (videoA != videoB)
                             return videoA;
                         return a.trackID < b.trackID;
                     });
}

// A player offers the tracks of a playlist in the order of its STN table: audio stream 1 is the first primary audio
// entry, whatever its PID. A mux gives out the PIDs of each kind of track in the order of the meta lines, which the
// window takes from the listing. The listing gave the tracks by PID, so a disc whose table orders them otherwise was
// remuxed with another first audio track: English where the disc offers French first. The tracks of each list of the
// table (primary audio, subtitles, secondary audio and so on) now take the places those tracks had, in the order of
// the table. Video still comes first, and a track the table does not name keeps its place.
static void orderAsPlaylist(vector<CheckStreamRez>& streams, const MPLSParser& mpls)
{
    // The lists in the order STN_table() stores them; the picture-in-picture subtitles follow the others in one list
    const int counts[] = {mpls.number_of_primary_video_stream_entries,
                          mpls.number_of_primary_audio_stream_entries,
                          mpls.number_of_PG_textST_stream_entries + mpls.number_of_PiP_PG_textST_stream_entries_plus,
                          mpls.number_of_IG_stream_entries,
                          mpls.number_of_secondary_audio_stream_entries,
                          mpls.number_of_secondary_video_stream_entries,
                          mpls.number_of_DolbyVision_video_stream_entries};
    // The list and the place in the table of each PID of the play item's clip; the first entry wins, as in
    // getStreamByPID
    std::map<int, std::pair<int, size_t>> places;
    size_t index = 0;
    for (int list = 0; list < static_cast<int>(std::size(counts)); ++list)
        for (int k = 0; k < counts[list] && index < mpls.m_streamInfo.size(); ++k, ++index)
        {
            const MPLSStreamInfo& entry = mpls.m_streamInfo[index];
            if (entry.streamPID && mpls.isInMainClip(entry))
                places.emplace(entry.streamPID, std::make_pair(list, index));
        }

    for (int list = 0; list < static_cast<int>(std::size(counts)); ++list)
    {
        std::vector<size_t> slots;
        std::vector<CheckStreamRez> tracks;
        for (size_t i = 0; i < streams.size(); ++i)
        {
            const auto itr = places.find(streams[i].trackID);
            if (itr != places.end() && itr->second.first == list)
            {
                slots.push_back(i);
                tracks.push_back(streams[i]);
            }
        }
        // the place of each track among its kind in the clip, before they take the playlist's order, and then in it
        for (size_t k = 0; k < tracks.size(); ++k) tracks[k].clipPlace = static_cast<int>(k + 1);
        std::stable_sort(tracks.begin(), tracks.end(), [&](const CheckStreamRez& a, const CheckStreamRez& b)
                         { return places.at(a.trackID).second < places.at(b.trackID).second; });
        for (size_t k = 0; k < tracks.size(); ++k) tracks[k].playlistPlace = static_cast<int>(k + 1);
        for (size_t k = 0; k < slots.size(); ++k) streams[slots[k]] = std::move(tracks[k]);
    }
}

// The playlist's details (languages, track order) come from its longest play item (chosenStnItem), but every track
// was described as the first clip has it. A short first clip whose sound is coded otherwise, a stereo intro before the
// 5.1 film, listed "Channels: 2" for the film's track. An audio track whose clip information gives the two clips
// another coding, layout or sample rate is now described as the chosen clip has it. Only then is that clip read, and
// quietly: what its readers report belongs to no line of the listing.
static void describeAsChosenClip(vector<CheckStreamRez>& streams, const string& firstClipInfo,
                                 const vector<LaterClip>& laterClips)
{
    const auto clip = std::find_if(laterClips.begin(), laterClips.end(), [](const LaterClip& c) { return c.chosen; });
    if (clip == laterClips.end() || firstClipInfo.empty() || clip->clipInfo == firstClipInfo)
        return;
    CLPIParser first, chosen;
    if (!first.parse(firstClipInfo.c_str()) || !chosen.parse(clip->clipInfo.c_str()))
        return;
    std::set<int> differ;
    for (const auto& [pid, a] : first.m_streamInfo)
    {
        const auto itr = chosen.m_streamInfo.find(pid);
        if (itr != chosen.m_streamInfo.end() && isAudioStreamType(a.stream_coding_type) &&
            (itr->second.stream_coding_type != a.stream_coding_type ||
             itr->second.audio_presentation_type != a.audio_presentation_type ||
             itr->second.sampling_frequency_index != a.sampling_frequency_index))
            differ.insert(pid);
    }
    if (differ.empty())
        return;
    DetectStreamRez rez;
    std::streambuf* const out = std::cout.rdbuf(nullptr);
    std::streambuf* const err = std::cerr.rdbuf(nullptr);
    const bool lastMsg = sLastMsg;
    const bool wasSilent = traceWarnings::silent;
    traceWarnings::silent = true;  // a warning given once a file is not used up by this look
    try
    {
        rez = METADemuxer::DetectStreamReader(readManager, clip->media, false);
    }
    catch (...)
    {
    }
    traceWarnings::silent = wasSilent;
    std::cout.rdbuf(out);
    std::cerr.rdbuf(err);
    sLastMsg = lastMsg;
    for (CheckStreamRez& s : streams)
    {
        if (!differ.count(s.trackID))
            continue;
        for (const CheckStreamRez& c : rez.streams)
            if (c.trackID == s.trackID && c.codecInfo.codecID == s.codecInfo.codecID && c.subTrack == s.subTrack &&
                !c.streamDescr.empty())
            {
                s.streamDescr = c.streamDescr;
                break;
            }
    }
}

// The languages of a DVD title listed with --show-title, by track: the IFO files give them, and the VOB files do not
static std::map<int, std::string> dvdTitleLanguages;

// What a playlist says of a track of its clips: that it is a secondary one, its language, and whether the playlist
// plays the track at all (unused, "Unselected" in the listing). True when the language was taken from the playlist
// where the clip says another; clipLang is then what the clip says.
//
// A disc says what language a stream is in TWICE, in the playlist and in the clip's CLPI, and a re-authored disc can
// have the two disagree. The language came from the CLPI alone, so such a disc was reported in the language the clip
// was originally in rather than the one the playlist offers.
//
// The playlist wins here, because it is what a player presents to the viewer and what the disc's own navigation
// uses. A bare .m2ts opened on its own has no playlist, so nothing changes there: the CLPI is still the only source.
static bool describeByPlaylist(CheckStreamRez& stream, MPLSParser& mpls, std::string& clipLang)
{
    const MPLSStreamInfo mplsStreamInfo = mpls.getStreamByPID(stream.trackID);
    if (!mplsStreamInfo.streamPID)
    {
        if (!(stream.codecInfo.codecID == CODEC_V_MPEG4_H264_DEP && mpls.isDependStreamExist))
            stream.unused = true;
        return false;
    }
    if (mplsStreamInfo.isSecondary)
        stream.isSecondary = true;
    const std::string mplsLang = applyLangCodeStyle(mplsStreamInfo.language_code);
    if (!isLanguageCode(mplsLang) || mplsLang == "und" || mplsLang == stream.lang)
        return false;
    clipLang = stream.lang;
    stream.lang = mplsLang;
    return true;
}

// The tracks of a playlist given as the source of a mux: those of its first clip and what its later clips add, in
// the order of the playlist, as the listing of the playlist has them
static DetectStreamRez listingOfPlaylist(const std::string& playlist)
{
    const bool shortExt = strToLowerCase(extractFileExt(playlist)) == "mpl";
    MPLSParser mplsParser;
    if (!mplsParser.parse(playlist.c_str()))
        THROW(ERR_SOURCE,
              "Can't parse play list file " << playlist << ": it is no Blu-ray playlist (MPLS), or it is damaged.")
    if (mplsParser.isDependStreamExist)
        THROW(ERR_USAGE, playlist << " is the playlist of a 3D title, whose two views go on lines of their own. "
                                  << "Write a meta file for it: tsMuxeR " << playlist << " lists its tracks.")
    if (mplsParser.m_playItems.empty())
        THROW(ERR_SOURCE, "The playlist " << playlist << " names no clip, so there is nothing to mux.")
    const string streamDir = METADemuxer::playlistStreamDir(playlist);
    // each clip under the name the disc has, in small letters or in capitals, as the mux opens it (clipNameAsOnDisc)
    const auto mediaOf = [&](const std::string& name)
    {
        const string media = METADemuxer::clipNameAsOnDisc(streamDir + name + ".", shortExt ? "mts" : "m2ts");
        return fileExists(media)
                   ? media
                   : METADemuxer::clipNameAsOnDisc(streamDir + string("SSIF") + getDirSeparator() + name + ".",
                                                   shortExt ? "sif" : "ssif");
    };
    const string first = mediaOf(mplsParser.m_playItems[0].fileName);
    if (!fileExists(first))
        THROW(ERR_FILE_NOT_FOUND, "Can't open file: " << streamDir + mplsParser.m_playItems[0].fileName
                                                      << (shortExt ? ".mts" : ".m2ts")
                                                      << ", the first clip of the playlist " << playlist)
    vector<LaterClip> laterClips;
    vector<string> laterFiles;
    const string clipInfoDir = streamDir + ".." + getDirSeparator() + "CLIPINF" + getDirSeparator();
    for (size_t i = 1; i < mplsParser.m_playItems.size(); ++i)
    {
        const string& name = mplsParser.m_playItems[i].fileName;
        const string media = mediaOf(name);
        if (!fileExists(media))
            continue;
        laterClips.push_back({media, METADemuxer::clipNameAsOnDisc(clipInfoDir + name + ".", shortExt ? "cpi" : "clpi"),
                              i == mplsParser.chosenStnItem()});
        laterFiles.push_back(media);
    }
    DetectStreamRez listing = METADemuxer::DetectStreamReader(readManager, first, false, laterFiles);
    if (!laterClips.empty())
        addTracksFromLaterClips(listing.streams, mplsParser, first, laterClips);
    orderAsPlaylist(listing.streams, mplsParser);
    // what the playlist says of each track, as the listing takes it: its language, a secondary track, and a track of
    // the clip that the playlist does not play, which is left out
    for (CheckStreamRez& stream : listing.streams)
        if (std::string clipLang; stream.codecInfo.codecID)
            describeByPlaylist(stream, mplsParser, clipLang);
    return listing;
}

void detectStreamReader(const char* fileName, MPLSParser* mplsParser, bool isSubMode,
                        const vector<LaterClip>* laterClips = nullptr, const string& firstClipInfo = string())
{
    // The later clips of a playlist also give a frame rate that a short first clip cannot give: the listing shows the
    // rate the mux takes, and the window writes it
    std::vector<std::string> laterFiles;
    if (mplsParser && laterClips)
        for (const LaterClip& clip : *laterClips) laterFiles.push_back(clip.media);
    DetectStreamRez streamInfo =
        METADemuxer::DetectStreamReader(readManager, fileName, mplsParser == nullptr, laterFiles);
    vector<CheckStreamRez>& streams = streamInfo.streams;
    if (mplsParser && laterClips && !laterClips->empty())
    {
        addTracksFromLaterClips(streams, *mplsParser, fileName, *laterClips);
        describeAsChosenClip(streams, firstClipInfo, *laterClips);
    }
    if (mplsParser)
        orderAsPlaylist(streams, *mplsParser);
    // A TS without a PAT, or without the PMT its PAT names, lists no track: the listing says why (the reason comes
    // from DetectStreamReader, which a mux calls as well and where it is no error). The dependent view of a 3D
    // playlist (isSubMode) only adds to the listing of its playlist, and is left out.
    if (streams.empty() && !isSubMode && !streamInfo.noTracksReason.empty())
        THROW(ERR_SOURCE, streamInfo.noTracksReason)

    // The film's name, as the disc gives it: the window names the output by it
    if (!isSubMode)
        if (const std::string title = discTitleOfSource(fileName); !title.empty())
        {
            LISTLINE("Disc title: " << title);
            if (jsonListing::active)
                jsonListing::doc().text("discTitle", title);
        }

    // A 3D disc's .m2ts names ONE view, so this file may be half a picture. The disc says so
    // in its playlists; say it too, on the video line, rather than leaving someone to find out
    // when the 3D they built plays flat.
    bool ssifIsBaseView = false;
    const std::string ssifPartner = bdFindSsifForM2ts(fileName, ssifIsBaseView);

    // A raw elementary stream has nowhere but its file name to carry a language or a delay,
    // and the muxer reads both from there. THE LISTING NEVER SAID SO. The window builds its
    // track table from these lines, so a file that was going to be tagged correctly showed an
    // empty language, and the only way to find out was to mux it and look afterwards.
    //
    // trackID is 0 exactly when there is no container track numbering, which is the same
    // condition the muxer uses to decide that the name is the only source there is.
    const std::string nameLang = langFromFileName(fileName);
    const int64_t nameDelay = delayFromFileName(fileName);

    for (unsigned i = 0; i < streams.size(); i++)
    {
        if (streams[i].trackID == 0)
        {
            // Only ever fill a gap. Anything the stream itself declared wins, exactly as an
            // explicit lang= or timeshift= wins over the name when the mux runs.
            if (streams[i].lang.empty())
                streams[i].lang = nameLang;
            if (streams[i].delay == 0)
                streams[i].delay = nameDelay;
        }
        if (streams[i].trackID != 0)
        {
            if (i > 0)
                LISTLINE("");
            LISTLINE("Track ID:    " << streams[i].trackID);
        }
        if (streams[i].codecInfo.codecID)
        {
            if (mplsParser)
            {
                // the language, a secondary track, a track the playlist does not play (describeByPlaylist)
                std::string clipLang;
                if (describeByPlaylist(streams[i], *mplsParser, clipLang))
                    LTRACE(LT_INFO, 2,
                           "Language for track " << streams[i].trackID << " taken from the playlist, "
                                                 << streams[i].lang << ", where the clip says "
                                                 << (clipLang.empty() ? "nothing" : clipLang));
            }

            if (const auto dvd = dvdTitleLanguages.find(streams[i].trackID);
                streams[i].lang.empty() && dvd != dvdTitleLanguages.end())
                streams[i].lang = dvd->second;
            string postfix;
            if (isSubMode && streams[i].codecInfo.codecID == CODEC_S_PGS)
                postfix = " (depended view)";
            LISTLINE("Stream type: " << streams[i].codecInfo.displayName << postfix);
            if (streams[i].isSecondary)
                LISTLINE("Secondary: 1");
            if (streams[i].unused)
                LISTLINE("Unselected: 1");

            LISTLINE("Stream ID:   " << streams[i].codecInfo.programName);
            std::string descr = streams[i].streamDescr;
            // The subtitles of the picture-in-picture video were listed as ordinary ones, numbered after the film's
            if (streams[i].codecInfo.codecID == CODEC_S_PGS && mplsParser &&
                mplsParser->getStreamByPID(streams[i].trackID).isPiP)
                descr += "   picture-in-picture subtitle";
            if (streams[i].codecInfo.codecID == CODEC_S_PGS && mplsParser && mplsParser->isDependStreamExist)
            {
                // PG stream
                MPLSStreamInfo mplsStreamInfo = mplsParser->getStreamByPID(streams[i].trackID);
                int pgTrackNum = mplsStreamInfo.streamPID - 0x1200;
                if (pgTrackNum >= 0)
                {
                    if (mplsStreamInfo.offsetId != 0xff)
                    {
                        descr += "   3d-plane: ";
                        descr += int32ToStr(mplsStreamInfo.offsetId);
                    }
                    else
                    {
                        descr += "   3d-plane: undefined";
                    }
                    if (mplsStreamInfo.isSSPG)
                    {
                        descr += "   (stereo, right=";
                        descr += (mplsStreamInfo.rightEye->type == 2 ? "dep-view " : "");
                        descr += int32ToStr(mplsStreamInfo.rightEye->streamPID);
                        descr += ", left=";
                        descr += (mplsStreamInfo.leftEye->type == 2 ? "dep-view " : "");
                        descr += int32ToStr(mplsStreamInfo.leftEye->streamPID);
                        descr += ")";
                    }
                    for (int a = 0; a < 2; ++a)
                    {
                        const MPLSStreamInfo::AlignedRef& ref = a == 0 ? mplsStreamInfo.topAS : mplsStreamInfo.bottomAS;
                        if (ref.pid)
                            descr += std::string(a == 0 ? "   (top aligned=" : "   (bottom aligned=") +
                                     (ref.type == 2 ? "dep-view " : "") + int32ToStr(ref.pid) + ")";
                    }
                }
                else
                {
                    // A stream the 3D table names as an eye of a stereo subtitle or as an aligned subtitle is muxed
                    // with the track it belongs to, in that track's language. It was listed as an unrelated subtitle
                    // in the clip's language.
                    std::string role;
                    const MPLSStreamInfo parent = mplsParser->getStreamReferencing(streams[i].trackID, role);
                    if (parent.streamPID)
                    {
                        descr += "   (3D " + role + " subtitle of track " + int32ToStr(parent.streamPID) +
                                 ", muxed with it)";
                        const std::string parentLang = applyLangCodeStyle(parent.language_code);
                        if (isLanguageCode(parentLang) && parentLang != "und")
                            streams[i].lang = parentLang;
                    }
                    else
                        descr += "   (disabled)";
                }
            }
            // Both halves are worth telling. The base view looks like ordinary 2D video, and
            // the dependent view is recognisable but says nothing about where its partner is.
            if (!ssifPartner.empty() && (streams[i].codecInfo.codecID == CODEC_V_MPEG4_H264 ||
                                         streams[i].codecInfo.codecID == CODEC_V_MPEG4_H264_DEP))
                descr += ssifIsBaseView ? "   3D: base view only, both views are in " + ssifPartner
                                        : "   3D: dependent view only, both views are in " + ssifPartner;
            LISTLINE("Stream info: " << descr);
            LISTLINE("Stream lang: " << streams[i].lang);
            // ** THE FULL LANGUAGE TAG OF A TRACK IS LISTED. ** A Matroska track can name its language in BCP 47, such
            // as fr-CA beside fr-FR, or zh-Hant, and the listing gave only the three letters every output takes, so two
            // dubs of one language could not be told apart. The tag the file gives is listed on a line of its own,
            // which the window and scripts that read "Stream lang: " pass over; a meta line takes it with lang=. A tag
            // of "und" (undetermined) says nothing and is not listed.
            if (!streams[i].langTag.empty() && streams[i].langTag != "und")
                LISTLINE("Stream language tag: " << streams[i].langTag);
            // ** THE SIZE OF A TRACK IS LISTED WHERE THE FILE COUNTS IT. ** How large a mux will be could not be told
            // before it was made. A Matroska file whose writer counted the bytes of each track gives them here (see
            // MatroskaDemuxer::getTrackBytes), and the window adds up the tracks that are ticked.
            if (streams[i].sizeBytes >= 0)
                LISTLINE("Stream size: " << streams[i].sizeBytes << " bytes");
            // Where a playlist puts the track among its kind, against where its clip has it (#52): a player numbers the
            // tracks in the playlist's order, which may differ from the clip's
            if (streams[i].playlistPlace > 0)
                LISTLINE("Stream order: playlist " << streams[i].playlistPlace << ", clip " << streams[i].clipPlace);
            // A Matroska track's name and the flags it has set, under the names the meta takes, so the window can
            // start from them. The name is the file's own text, on one line.
            if (!streams[i].name.empty())
            {
                std::string name = streams[i].name;
                for (char& c : name)
                    if (c == '\r' || c == '\n')
                        c = ' ';
                LISTLINE("Stream name: " << name);
            }
            std::vector<std::string> flagNames;  // the flags set, under the names the meta takes
            if (!streams[i].flags.empty())
            {
                static const std::pair<const char*, const char*> NAMES[] = {
                    {"forced=1", "forced"},          {"hearing=1", "hearing-impaired"},
                    {"visual=1", "visual-impaired"}, {"descriptions=1", "text-descriptions"},
                    {"original=1", "original"},      {"commentary=1", "commentary"},
                    {"enabled=0", "enabled=no"}};
                std::string set;
                for (const std::string& item : splitStr(streams[i].flags.c_str(), ','))
                    for (const auto& [src, option] : NAMES)
                        if (item == src)
                        {
                            set += std::string(set.empty() ? "" : ", ") + option;
                            flagNames.emplace_back(option);
                        }
                if (!set.empty())
                    LISTLINE("Stream flags: " << set);
            }
            if (streams[i].delay)
                LISTLINE("Stream delay: " << streams[i].delay);
            int subTrackShown = 0;
            if (streams[i].multiSubStream)
            {
                // Print what the entry says it is. Deriving the number from the codec id worked
                // only while the two halves of a combined track had different ids; a merged dual
                // layer Dolby Vision track is two HEVC entries, and its numbering runs the
                // opposite way round from the MVC one.
                const int subTrack = streams[i].subTrack != 0
                                         ? streams[i].subTrack
                                         : (streams[i].codecInfo.codecID == CODEC_V_MPEG4_H264_DEP ? 1 : 2);
                LISTLINE("subTrack: " << subTrack);
                subTrackShown = subTrack;
            }
            // --json: the same facts as the lines above, as one object of "tracks"
            if (jsonListing::active)
            {
                jsonListing::Value& track = jsonListing::doc().list("tracks").addObject();
                if (streams[i].trackID != 0)
                    track.number("id", streams[i].trackID);
                const std::string& codecName = streams[i].codecInfo.programName;
                track.text("kind", codecName.rfind("V_", 0) == 0           ? "video"
                                   : codecName.rfind("A_", 0) == 0         ? "audio"
                                   : codecName == igsCodecInfo.programName ? "graphics"
                                   : codecName.rfind("S_", 0) == 0         ? "subtitle"
                                                                           : "other");
                track.text("type", streams[i].codecInfo.displayName);
                track.text("codec", codecName);
                track.text("info", descr);
                if (!streams[i].lang.empty())
                    track.text("language", streams[i].lang);
                if (!streams[i].langTag.empty() && streams[i].langTag != "und")
                    track.text("languageTag", streams[i].langTag);
                if (!streams[i].name.empty())
                    track.text("name", streams[i].name);
                if (!flagNames.empty())
                {
                    jsonListing::Value& flags = track.list("flags");
                    for (const std::string& flag : flagNames) flags.addText(flag);
                }
                if (streams[i].sizeBytes >= 0)
                    track.number("bytes", streams[i].sizeBytes);
                if (streams[i].delay)
                    track.number("delayMs", streams[i].delay);
                if (subTrackShown)
                    track.number("subTrack", subTrackShown);
                if (streams[i].isSecondary)
                    track.flag("secondary", true);
                if (streams[i].unused)
                    track.flag("unselected", true);
                if (isSubMode)
                    track.flag("dependentView", true);
                if (streams[i].playlistPlace > 0)
                    track.number("playlistOrder", streams[i].playlistPlace).number("clipOrder", streams[i].clipPlace);
            }
        }
        else
        {
            // No reader accepted this track. When it came from a TS/M2TS we still know what the
            // PMT called it, so say so instead of leaving the user with a bare failure. These
            // lines deliberately avoid the "Stream type: "/"Stream ID:   " prefixes the GUI
            // parses, so an unmuxable track is reported without being offered as selectable.
            const char* known = nullptr;
            std::string aribKnown;  // ISDB captions, named with their service
            switch (static_cast<StreamType>(streams[i].containerStreamType))
            {
            case StreamType::SUB_IGS:
                known = "Interactive Graphics, the disc's menu overlay";
                break;
            case StreamType::SUB_TGS:
                known = "Text subtitles (Text-ST)";
                break;
            case StreamType::PRIVATE_DATA:
                // 0x06 on its own says only "private data". The descriptor beside it says what
                // that data really is, and without it this track was reported as an unknown
                // number, which is what issue 878 describes as being ignored.
                if (streams[i].containerDvbDescriptor == static_cast<int>(TSDescriptorTag::DVB_SUBTITLING))
                    known = "DVB bitmap subtitles (EN 300 743)";
                else if (streams[i].containerDvbDescriptor == static_cast<int>(TSDescriptorTag::DVB_TELETEXT))
                    known = "EBU teletext (EN 300 468)";
                // ISDB-T and ISDB-Tb captions (ARIB STD-B24, ABNT NBR 15606): named by the data_component_id, the
                // service by the component tag. They were "Can't detect stream type".
                else if (streams[i].containerDataComponentId == 0x0008 || streams[i].containerDataComponentId == 0x0012)
                {
                    const int tag = streams[i].containerComponentTag;
                    aribKnown = std::string("ARIB captions") +
                                (streams[i].containerDataComponentId == 0x0012 || tag == 0x87 ? " of the 1seg service"
                                 : tag >= 0x38 && tag <= 0x3F                                 ? ", superimposed text"
                                                                                              : "");
                    known = aribKnown.c_str();
                }
                break;
            default:
                break;
            }
            // ** AVS IS NAMED. ** The video and sound of Chinese broadcasts (AVS, AVS2, AVS3) are not read, and such
            // a track was "Can't detect stream type (the container declares stream type 0x42)", which says a number
            // where a name is known. The sound beside it (MPEG audio, AC-3) is read as before.
            switch (streams[i].containerStreamType)
            {
            case 0x42:
                known = "AVS video";
                break;
            case 0xD2:
                known = "AVS2 video";
                break;
            case 0xD4:
                known = "AVS3 video";
                break;
            case 0xD5:
                known = "AVS3 audio";
                break;
            default:
                break;
            }
            std::ostringstream said;
            if (!streams[i].notSupported.empty())
                said << "Not supported: " << streams[i].notSupported
                     << (streams[i].notSupported.find("encrypted") != std::string::npos
                             ? ". tsMuxeR cannot read an encrypted track, so the track is skipped."
                         // a reason of its own, as the reader's refusal of a PCM track
                         : streams[i].notSupported.back() == '.'
                             ? " The track is skipped."
                             : ". Muxing this kind of track is not implemented, so the track is skipped.");
            else if (known)
            {
                // The descriptor goes in the line as well as the stream type. The window rebuilds
                // this sentence in its own language from the numbers, and stream type 0x06 on its
                // own says only "private data": the descriptor beside it is the whole difference
                // between subtitles and teletext, so without it the window cannot translate them.
                std::ostringstream codes;
                codes << "stream type 0x" << std::hex << streams[i].containerStreamType << std::dec;
                if (streams[i].containerDvbDescriptor)
                    codes << ", descriptor 0x" << std::hex << streams[i].containerDvbDescriptor << std::dec;
                else if (!aribKnown.empty())
                    codes << ", data component 0x" << std::hex << std::setw(4) << std::setfill('0')
                          << streams[i].containerDataComponentId << std::dec << std::setfill(' ');
                // Interactive Graphics has an input of its own, the .mnu file, and the line says so.
                const bool menu = static_cast<StreamType>(streams[i].containerStreamType) == StreamType::SUB_IGS;
                said << "Not supported: " << known << " (" << codes.str()
                     << (menu ? "). It can be muxed only from an .mnu file, so the track is skipped."
                              : "). Muxing this stream type is not implemented, so the track is skipped.");
            }
            else if (streams[i].containerStreamType)
                said << "Can't detect stream type (the container declares stream type 0x" << std::hex
                     << streams[i].containerStreamType << std::dec << ")";
            // A Matroska track says what it is by its CodecID, which is worth passing on: "V_FFV1" says why at once,
            // and for a codec tsMuxeR reads it points at the data instead.
            else if (!streams[i].codecId.empty())
                said << "Can't detect stream type (Matroska codec " << streams[i].codecId << ")";
            else
                said << "Can't detect stream type";
            LISTLINE(said.str());
            // --json: a track that is not offered, with the reason as the listing says it
            if (jsonListing::active)
            {
                jsonListing::Value& track = jsonListing::doc().list("notOffered").addObject();
                if (streams[i].trackID != 0)
                    track.number("id", streams[i].trackID);
                track.text("reason", said.str());
                if (streams[i].containerStreamType)
                    track.number("streamType", streams[i].containerStreamType);
                if (!streams[i].codecId.empty())
                    track.text("matroskaCodec", streams[i].codecId);
            }
        }
    }

    // The playlist's streams that are not in its clips but in a clip a sub path plays, as a disc's text subtitles
    // always are. They were left out of the listing without a word, so a playlist with subtitles of that kind seemed
    // to have none, and the user could not know a track was dropped. Under "Not supported:", which the window shows
    // as a track that is not offered (it rebuilds the text for a text subtitle from the stream type). Subtitles, audio
    // (the music of a slideshow) and video (a picture-in-picture of a clip of its own): a pop-up menu in a clip of its
    // own is how most discs carry it, and is no track a mux could have had.
    if (mplsParser)
    {
        for (const MPLSStreamInfo& entry : mplsParser->getOutOfMuxStreams())
        {
            const auto codingType = static_cast<int>(entry.stream_coding_type);
            const std::string kind = MPLSParser::outOfMuxTrackKind(entry);
            if (codingType != 0x90 && codingType != 0x92 && kind.empty())
                continue;
            // A text subtitle of the playlist is offered from its own clip, where the playlist puts it. The meta line
            // names the clip, and the delay places it on the timeline of the playlist.
            if (codingType == 0x92 && entry.refSubPathId >= 0 &&
                static_cast<size_t>(entry.refSubPathId) < mplsParser->m_subPaths.size() &&
                !mplsParser->m_subPaths[entry.refSubPathId].clips.empty())
            {
                const std::string clipFile = METADemuxer::findBluRayFile(
                    extractFileDir(fileName), "STREAM", mplsParser->m_subPaths[entry.refSubPathId].clips[0] + ".m2ts");
                int shift = 0;
                if (!clipFile.empty() && mplsParser->subPathShiftMs(entry.refSubPathId, shift))
                {
                    if (mplsParser->m_subPaths[entry.refSubPathId].clips.size() > 1)
                        LTRACE(LT_WARN, 2,
                               "Warning: the text subtitles of language "
                                   << applyLangCodeStyle(entry.language_code) << " are played from "
                                   << mplsParser->m_subPaths[entry.refSubPathId].clips.size()
                                   << " clips. Only the first is offered.");
                    LISTLINE("");
                    LISTLINE("Track ID:    " << entry.streamPID);
                    LISTLINE("Stream type: SRT");
                    LISTLINE("Stream ID:   S_TEXT/UTF8");
                    LISTLINE("Stream info: TextST text subtitles");
                    LISTLINE("Stream lang: " << applyLangCodeStyle(entry.language_code));
                    if (shift != 0)
                        LISTLINE("Stream delay: " << shift);
                    LISTLINE("Stream file: " << clipFile);
                    if (jsonListing::active)
                    {
                        jsonListing::Value& track = jsonListing::doc().list("tracks").addObject();
                        track.number("id", entry.streamPID).text("kind", "subtitle").text("type", "SRT");
                        track.text("codec", "S_TEXT/UTF8").text("info", "TextST text subtitles");
                        if (const std::string textLang = applyLangCodeStyle(entry.language_code); !textLang.empty())
                            track.text("language", textLang);
                        if (shift != 0)
                            track.number("delayMs", shift);
                        track.text("file", clipFile);
                    }
                    continue;
                }
            }
            std::string clip;
            if (entry.refSubPathId >= 0 && static_cast<size_t>(entry.refSubPathId) < mplsParser->m_subPaths.size() &&
                !mplsParser->m_subPaths[entry.refSubPathId].clips.empty())
                clip = "clip " + mplsParser->m_subPaths[entry.refSubPathId].clips[0] + ", ";
            const std::string lang = applyLangCodeStyle(entry.language_code);
            std::ostringstream where;
            where << "stream type 0x" << std::hex << codingType << ", PID 0x" << entry.streamPID << std::dec
                  << (isLanguageCode(lang) ? ", language " + lang : std::string()) << ", " << clip << "sub path "
                  << entry.refSubPathId;
            const std::string what = codingType == 0x92   ? "Text subtitles (Text-ST)"
                                     : codingType == 0x90 ? "Presentation graphics subtitles in a separate clip"
                                                          : kind + " in a separate clip";
            const std::string reason = "Not supported: " + what + " (" + where.str() +
                                       "). The playlist plays it from a clip of its own, and a stream of such a "
                                       "clip is not muxed from the playlist, so the track is skipped.";
            LISTLINE("");
            LISTLINE(reason);
            if (jsonListing::active)
            {
                jsonListing::Value& track = jsonListing::doc().list("notOffered").addObject();
                track.number("id", entry.streamPID).text("reason", reason).number("streamType", codingType);
                if (isLanguageCode(lang))
                    track.text("language", lang);
            }
        }
    }

    AVChapters& chapters = streamInfo.chapters;
    // The application that wrote a Matroska file, on one line: the window asks whether an AC-3 track beside a TrueHD
    // track is its core, and in a file tsMuxeR wrote it is. Control characters of the file's text are left out.
    std::string writingApp;
    for (const char c : streamInfo.writingApp)
        if (static_cast<unsigned char>(c) >= 0x20)
            writingApp += c;
    const bool timeLines =
        !chapters.empty() || streamInfo.fileDurationNano > 0 || streamInfo.videoEndNano > 0 || !writingApp.empty();
    // --json: the same as the lines below, in seconds; the marks as "chapters". The dependent view of a 3D playlist
    // (isSubMode) only adds its tracks.
    if (jsonListing::active)
    {
        jsonListing::Value& d = jsonListing::doc();
        if (!isSubMode && !writingApp.empty())
            d.text("writingApplication", writingApp);
        if (!isSubMode && streamInfo.fileDurationNano)
            d.seconds("durationSeconds", static_cast<double>(streamInfo.fileDurationNano) / 1e9);
        if (!isSubMode && streamInfo.videoEndNano > 0)
        {
            d.seconds("videoStartSeconds", static_cast<double>(streamInfo.videoStartNano) / 1e9);
            d.seconds("videoEndSeconds", static_cast<double>(streamInfo.videoEndNano) / 1e9);
        }
        if (!isSubMode && !chapters.empty())
        {
            jsonListing::Value& marks = d.list("chapters");
            for (size_t j = 0; j < chapters.size(); j++) marks.addSeconds(static_cast<double>(chapters[j].start) / 1e9);
        }
        return;
    }
    if (timeLines)
        LTRACE(LT_INFO, 2, "");
    if (!writingApp.empty())
        LTRACE(LT_INFO, 2, "Writing application: " << writingApp);
    if (streamInfo.fileDurationNano)
        LTRACE(LT_INFO, 2, "Duration: " << floatToTime((double)streamInfo.fileDurationNano / 1e9));
    // Where the video starts and ends on the file's own clock. A join puts the next file where the video ends, which
    // is not always where the Duration ends, and the window places the chapters of joined files by these two lines.
    if (streamInfo.videoEndNano > 0)
    {
        LTRACE(LT_INFO, 2, "Video start: " << floatToTime((double)streamInfo.videoStartNano / 1e9));
        LTRACE(LT_INFO, 2, "Video end: " << floatToTime((double)streamInfo.videoEndNano / 1e9));
    }
    for (size_t j = 0; j < chapters.size(); j++)
    {
        uint64_t time = chapters[j].start;
        if (j % 5 == 0)
        {
            LTRACE(LT_INFO, 2, "");
            LTRACE2(LT_INFO, "Marks: ")
        }
        LTRACE2(LT_INFO, floatToTime((double)time / 1e9) << " ")
    }
    if (timeLines)
        LTRACE(LT_INFO, 2, "");
}

// The same answer as the meta path gives, from one place (METADemuxer::playlistStreamDir).
string getBlurayStreamDir(const string& mplsName) { return METADemuxer::playlistStreamDir(mplsName); }

// A blank pattern with the frame rate in its sequence parameter set (the first NAL unit) set to fps, as the H.264
// reader sets it for fps= on a track: the pattern states 23.976 (or 29.97 or 25 when interlaced), and the blank of a
// title at another rate was decoded as "Frame rate: 23.976" with a line that the rate was changed.
static std::vector<uint8_t> blankPatternAt(uint8_t* pattern, const int patternSize, const double fps)
{
    uint8_t* const end = pattern + patternSize;
    uint8_t* const nal = pattern + 4;  // after the start code 00 00 00 01
    uint8_t* const spsEnd = NALUnit::findNALWithStartCode(nal, end, true);
    SPSUnit sps;
    sps.decodeBuffer(nal, spsEnd);
    std::vector<uint8_t> rez(static_cast<size_t>(patternSize) + 64);
    long spsLen = -1;
    if (sps.deserialize() == 0 && fabs(sps.getFPS() - fps) > 5e-5)  // the reader's margin (mpegStreamReader.cpp)
    {
        sps.setFps(fps);
        spsLen = sps.serializeBuffer(rez.data(), rez.data() + 64 + (spsEnd - pattern), true);
    }
    if (spsLen <= 0)
        return std::vector<uint8_t>(pattern, end);
    std::copy(spsEnd, end, rez.begin() + spsLen);
    rez.resize(static_cast<size_t>(spsLen) + (end - spsEnd));
    return rez;
}

static std::string utf8Path(const std::filesystem::path& p);

// ** A FOLDER FOR TEMPORARY FILES THAT IS NOT THERE IS SAID. ** Where the system gives none (TMPDIR, TMP or TEMP names
// a folder that is not there, or a file), the files tsMuxeR writes there (the copy of a sample, its report, the meta
// file of a source, the video of a blank playlist) went to the working folder without a word. They still do, and the
// first of them says so.
static std::filesystem::path tempFolder()
{
    std::error_code ec;
    std::filesystem::path folder = std::filesystem::temp_directory_path(ec);
    if (!ec)
        return folder;
    static bool said = false;
    if (!said)
    {
        said = true;
        std::string why = ec.message();
        while (!why.empty() && (why.back() == '.' || why.back() == ' ' || why.back() == '\r' || why.back() == '\n'))
            why.pop_back();  // as some systems end it
        LTRACE(LT_WARN, 2,
               "Warning: the folder for temporary files cannot be used: "
                   << why << ". Set TMPDIR, TMP or TEMP to a folder that is there. The working folder is used in its "
                   << "place.");
    }
    return {};
}

// The blank playlist's video, in the temp folder. It was written beside the program, which a user may not be able to
// write to: an installed program, an AppImage. The job then stopped after the whole mux, and the finished output was
// removed with it.
static string blankStreamName()
{
    const auto fname_time = std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::high_resolution_clock::now().time_since_epoch())
                                .count();
    return utf8Path(tempFolder() / ("tsMuxeR_blank_" + std::to_string(fname_time) + ".264"));
}

// ** THE TEMP FOLDER IS TRIED BEFORE THE MUX. ** The blank playlist's video is written there after the mux: a temp
// folder that cannot be written stopped the job then, after the whole mux, and the new disc was removed. A file is
// made there and removed again before the output is written.
static void tryBlankStreamFolder()
{
    const string name = blankStreamName();
    File file;
    if (!file.open(name.c_str(), File::ofWrite | File::ofForReal))
        THROW(ERR_OUTPUT, "can't create file " << name)
    file.close();
    deleteFile(name);
}

void muxBlankPL(BlurayHelper& blurayHelper, const PIDListMap& pidList, DiskType dt, int blankNum)
{
    unsigned videoWidth = 1920;
    unsigned videoHeight = 1080;
    double fps = 23.976;
    bool interlaced = false;
    for (const auto& [pid, si] : pidList)
    {
        const PMTStreamInfo& streamInfo = si;
        const auto streamReader = dynamic_cast<MPEGStreamReader*>(streamInfo.m_codecReader);
        if (streamReader)
        {
            videoWidth = streamReader->getStreamWidth();
            videoHeight = streamReader->getStreamHeight();
            if (streamReader->getFPS() > 0)
                fps = streamReader->getFPS();
            interlaced = streamReader->getInterlaced();
            break;
        }
    }
    // The blank has the title's frame rate and scan, so that a player keeps its output mode from the blank to the
    // title. It was 23.976 progressive for every title: a 480i title got a 480p blank, which is no disc format, and a
    // 1080i, 576i or 720p 59.94 title a blank in another mode.
    uint8_t* pattern;
    int patternSize;
    bool isNtsc = videoWidth <= 854 && videoHeight <= 480 && (fabs(25 - fps) >= 0.5 && fabs(50 - fps) >= 0.5);
    bool isPal = videoWidth <= 1024 && videoHeight <= 576 && (fabs(25 - fps) < 0.5 || fabs(50 - fps) < 0.5);
    if (isNtsc)
    {
        pattern = interlaced ? pattern_ntsc_i : pattern_ntsc;
        patternSize = interlaced ? sizeof(pattern_ntsc_i) : sizeof(pattern_ntsc);
    }
    else if (isPal)
    {
        pattern = interlaced ? pattern_pal_i : pattern_pal;
        patternSize = interlaced ? sizeof(pattern_pal_i) : sizeof(pattern_pal);
    }
    else if (videoWidth >= 1300)
    {
        pattern = interlaced ? pattern_1920_i : pattern_1920;
        patternSize = interlaced ? sizeof(pattern_1920_i) : sizeof(pattern_1920);
    }
    else
    {
        pattern = pattern_1280;
        patternSize = sizeof(pattern_1280);
    }
    const string tmpFileName = blankStreamName();  // (blankStreamName, tryBlankStreamFolder)
    // Gone on every way out, a mux that fails as well. Before the File, which closes first.
    struct TemporaryFile
    {
        const string& name;
        ~TemporaryFile() { deleteFile(name); }
    } temporaryFile{tmpFileName};
    File file;
    if (!file.open(tmpFileName.c_str(), File::ofWrite | File::ofForReal))
        THROW(ERR_OUTPUT, "can't create file " << tmpFileName)
    // About half a second, as three patterns of four pictures are at 23.976: more of them at a higher rate
    const std::vector<uint8_t> blank = blankPatternAt(pattern, patternSize, fps);
    const int repeats = (std::max)(3, static_cast<int>(lround(fps / 8.0)));
    for (int i = 0; i < repeats; ++i)
    {
        if (file.write(blank.data(), static_cast<uint32_t>(blank.size())) != static_cast<int>(blank.size()))
            THROW(ERR_OUTPUT, "can't write data to file " << tmpFileName)
    }
    file.close();
    map<string, string> videoParams;
    videoParams["insertSEI"];
    std::ostringstream fpsText;
    fpsText << std::setprecision(15) << fps;
    videoParams["fps"] = fpsText.str();
    {
        MuxerManager muxerManager(readManager, tsMuxerFactory);
        // Its progress lines came after the finishing line of the main mux, from 0 percent again, with no finishing
        // line of their own: a window that shows the figure went back to 0 at the end of the job
        muxerManager.setQuiet();
        muxerManager.parseMuxOpt("MUXOPT --no-pcr-on-video-pid --vbr --avchd --vbv-len=500");
        muxerManager.addStream("V_MPEG4/ISO/AVC", tmpFileName, videoParams);
        string dstFile = blurayHelper.m2tsFileName(blankNum);
        muxerManager.doMux(dstFile, &blurayHelper);

        auto tsMuxer = dynamic_cast<TSMuxer*>(muxerManager.getMainMuxer());

        blurayHelper.createMPLSFile(tsMuxer, nullptr, 0, vector<double>(), dt, blankNum, false);
        blurayHelper.createCLPIFile(tsMuxer, blankNum, true);
    }
}

void doTruncatedFile(const char* fileName, const int64_t offset)
{
    File f;
    File outFile;

    f.open(fileName, File::ofRead);
    const std::string outName = std::string(fileName) + std::string(".back");
    outFile.open(outName.c_str(), File::ofWrite);

    constexpr uint32_t bufSize = 1024 * 64;
    const auto buffer = new uint8_t[bufSize];
    f.seek(offset);
    int readed = f.read(buffer, bufSize);
    while (readed > 0)
    {
        outFile.write(buffer, readed);
        readed = f.read(buffer, bufSize);
    }
}

void showHelp()
{
    constexpr char help[] =
        R"help(
tsMuxeR is a simple program to mux video to TS/M2TS/MKV files or create BD disks.
tsMuxeR does not re-encode video. It starts your own ffmpeg only to convert
sound when asked (convert=, stereo=, --convert-audio) and to make the picture
of a Dolby Vision layer on a Blu-ray output (see --ffmpeg).

Examples:
    tsMuxeR <media file name>
    tsMuxeR <meta file name> <out file/dir name>

tsMuxeR can be run in track detection mode or muxing mode. If tsMuxeR is run
with only one argument, then the program displays track information required to
construct a meta file. When running with two arguments, tsMuxeR starts the
muxing or demuxing process.

A file inside a disc image is read without mounting the image: give its path
after the image, as film.iso/BDMV/PLAYLIST/00011.mpls.
A Blu-ray or DVD disc folder or image given alone lists its titles, the main film
first: tsMuxeR [--all-playlists] [--min-title-length=<seconds>] <disc>
tsMuxeR --show-title=<number|main> <disc> lists the tracks of one title.
A folder of disc folders or images given alone names the discs in it.
--json before the source gives any of these listings, of a file, a playlist
or a disc, as one JSON document on the standard output, for a program to read:
tsMuxeR --json <source>. Nothing else is written. See USAGE.md for its members.
On a meta line, title=main or title=<number> after a disc folder or image
takes that title: the playlist of a Blu-ray, the cells of a DVD title.
dvd-title=<number> names a DVD title by the disc's own number.
angle=<n> on such a line, or on the line of a playlist, takes that angle.

Meta file format:
A meta file is a text file in UTF-8 (see USAGE.md, Encoding), usually named
.meta. Given with an output, the first name is read as a meta file whatever
its ending (a text subtitle file is refused as one). A file that is not text
is taken as a source and muxed with all its tracks into a .ts, .m2ts or .mkv
output; a disc or a demux needs a meta file.
This file defines the files you want to multiplex. A line that begins with #
is left out; the GUI writes unticked tracks so.
The first line of a meta file contains additional parameters that apply to all
tracks. In this case the first line should begin with the word MUXOPT.

The following lines form a list of tracks and their parameters.  The format is
as follows:   <code name>,   <file name>,   <parameters>   Parameters are
separated with commas, with each parameter consisting of a name and a value,
separated with an equals sign.
Example of META file:

MUXOPT --blu-ray
V_MPEG4/ISO/AVC, D:/media/test/stream.h264, fps=25
A_AC3, D:/media/test/stream.ac3, timeshift=-10000ms

In this example one AC3 audio stream and one H264 video stream are multiplexed
into BD disc. The input file name can reference an elementary stream or a track
located inside a container.

Supported input containers:
- TS/M2TS/MTS/M2T/SSIF
- EVO/VOB/MPG/MPEG
- MKV/MKA/MKS/MK3D/WebM
- MOV/MP4/M4A/M4V
- Ogg/OGA/Opus
- WavPack (.wv)
- MPLS (Blu-ray media play list file)
- Blu-ray and DVD disc folders and disc images
Elementary streams (such as .264, .hevc, .ac3, .dts, IVF, WAV and W64) and
subtitle files (.srt, .vtt, .ass, .ssa, .sup, .idx with .sub) are read too,
and IG files (.mnu).

Names of codecs in the meta file:
- V_MPEGI/ISO/VVC   H.266/VVC
- V_MPEGH/ISO/HEVC  H.265/HEVC
- V_MPEG4/ISO/AVC   H.264/AVC
- V_MPEG4/ISO/MVC   H.264/MVC
- V_MS/VFW/WVC1     VC1
- V_MPEG-2          MPEG2
- V_AV1             AV1
- V_VP8             VP8, from MKV/WebM/IVF, to MKV output or demuxed to .ivf
- V_VP9             VP9, from MKV/WebM/IVF, to MKV output or demuxed to .ivf
- V_MPEG4/ISO/ASP   MPEG-4 Part 2 video, from MP4/MOV, copied into MKV output only
- V_PRORES          Apple ProRes, from MOV, copied into MKV output only
- A_AC3             AC3/AC3+/TRUE-HD
- A_MLP             TRUE-HD (standalone TrueHD stream). For Blu-ray style TrueHD + AC-3 core from an MKV that
                    stores them as separate tracks, use merge-ac3-track=<n> with track=<TrueHD n> (see below).
- A_AAC             AAC
- A_DTS             DTS/DTS-Express/DTS-HD
- A_MP3             MPEG audio layer 1/2/3
- A_FLAC            FLAC, to MKV output or demuxed only
- A_OPUS            Opus, also from an Ogg file, to TS or MKV output or demuxed only
- A_VORBIS          Vorbis, from MKV/WebM/MP4 or an Ogg file, to MKV output or demuxed to .ogg
- A_ALAC            Apple Lossless, from MKV, to MKV output only
- A_WAVPACK4        WavPack, from MKV or a .wv file, to MKV output or demuxed
                    to .wv
- A_LPCM            raw pcm data or PCM WAV file: 8 to 32 bit, or 32 or 64 bit
                    float; a disc and a TS get 16 or 24 bit
- S_HDMV/PGS        Presentation graphic stream (BD subtitle format)
- S_HDMV/IGS        Interactive Graphics stream (IG), from an .mnu file, to a
                    Blu-ray, TS or M2TS output or demuxed to .mnu only
- S_TEXT/UTF8        SRT subtitle format. Encoding MUST be UTF-8/UTF-16/UTF-32
- S_ARIBSUB          ARIB captions of an ISDB recording. Matroska output only.

Each track may have additional parameters. Track parameters do not have dashes.
If a parameter's value consists of several words, it must be enclosed in quotes.

Common additional parameters for any type of track:
- track             track number if input file is a container.
- lang              track language: three letters, an ISO 639-2 code such as eng
                    or deu, or a BCP 47 tag such as de, pt-BR or zh-Hant.

Additional parameters for audio tracks:
- timeshift         Shift a track by the given time: 120ms, 1.5s, 500us or 2000ns.
                    A number alone is in milliseconds. Video and subtitles too.
                    Can be negative.
- convert           Converts the track by your ffmpeg (see --ffmpeg), to a kind a Blu-ray
                    carries: convert=ac3, convert=ac3:448 (an AC-3 rate in kbit/s, 32 to
                    640; usual are 192 to 320 for stereo and 384 to 640 for more
                    channels; ffmpeg may not encode many channels at a low rate, and the
                    job then says so),
                    convert=lpcm, convert=lpcm:24 (or 16 bit), convert=lpcm:24:96 (48, 96
                    or 192 kHz); :stereo makes it stereo, such as
                    convert=ac3:224:stereo. Without a rate the choice is made from the
                    track: AC-3 a step above the rate of a lossy track (AC-3 needs more
                    bits than AAC for the same sound), the most for a lossless one; LPCM
                    as the track's bits and rate where a disc takes them, 16 bit for a
                    lossy track. The converted sound starts where the picture of the same
                    file starts, as the track did. A track of a join, a playlist or a disc
                    is not converted: mux it into one Matroska file first.
                    convert=none keeps the track as it is (beside a stereo= track).
- stereo            Adds a stereo track of the same sound, converted as above: stereo=ac3,
                    stereo=ac3:224, stereo=lpcm. Not the default track of the output.
- down-to-dts       Available only for DTS-HD tracks. Filter out HD part.
- down-to-ac3       For TRUE-HD and E-AC3 (DD+) tracks. Keep the AC-3 core, drop the HD part.
- drop-ac3-core     A Blu-ray TrueHD stream carries an AC-3 core beside its
                    lossless part; Matroska cannot hold the two in one track, so the core is written
                    as a track of its own and merge-ac3-track= puts them back together when the file
                    is muxed to a disc again. Add this to leave the core out and keep the lossless
                    stream alone, at the cost of not being able to author a spec-legal disc from it.
                    On a demux it does the same: the file holds the lossless stream on its own and
                    is named .thd rather than .ac3+thd, which is what a decoder that cannot read
                    the disc form needs. Without it the demux is unchanged.
- w64               On a demux only, and only for an LPCM track. Writes the audio as
                    Sony Wave64 instead of RIFF WAVE, with the extension .w64. A RIFF
                    header states its sizes in 32 bits, so it cannot describe a file
                    past 4 GiB and a long track comes out as two; Wave64 is the same
                    audio with 64 bit sizes and stays one file. tsMuxeR reads both.
- split-ac3-core    On a demux only, and only for the disc form of a TrueHD track. Writes the
                    two halves as files of their own, .thd and .ac3, beside the .ac3+thd holding
                    the pair, in one pass over the source instead of three. The .ac3+thd file is
                    the bytes exactly as the disc carries them; the other two are what a decoder
                    that cannot read the pair wants. It costs twice the disk space of the one
                    file, so ask for it when you want the halves rather than by habit.
- secondary         Mux as secondary audio. A Blu-ray player plays DD+ without
                    an AC-3 core and DTS Express as secondary audio; on a
                    Blu-ray disc any other track marked so is muxed with a
                    warning.
- default           Mark this track as the default. Used for Blu-ray, and written as the
                    Matroska default flag when the output is MKV. Without it the first track
                    of each type is the default.
- track-name        Track name, MKV output only. Shown by players in the track list.
                    Put it in quotes when it has a comma: track-name="Director, commentary".
- forced, hearing-impaired, visual-impaired, text-descriptions, original, commentary
                    Matroska track flags, MKV output only: forced subtitles, made for the
                    hearing or the visually impaired, text descriptions of the picture,
                    the original language, commentary. =1 (or the name alone) sets the
                    flag, =0 clears it. A Matroska source's own flags are kept otherwise.
- enabled           MKV output only: enabled=0 (or =no) marks the track as one a player
                    does not play (FlagEnabled 0). Every track is enabled otherwise.
- stretch           Stretch audio by a given factor. Can be a decimal value or a
                    fraction (e.g. 25/24), from 0.5 up to 2. Useful for fixing A/V
                    sync issues caused by frame rate discrepancies. Audio tracks only.

TrueHD + AC-3 core merge (TrueHD from a container file, such as an MKV):
- merge-ac3-track   Track number of a classic AC-3 (Dolby Digital) stream of the same file to interleave with this A_MLP
                    TrueHD track for BD muxing. Requires track=<TrueHD track number>; do not add the AC-3 track as
                    a separate line in the meta file.
                    Example: A_MLP, "movie.mkv", track=2, merge-ac3-track=3
An MKV that tsMuxeR wrote from a disc already holds that pair: the lossless track and the disc's own AC-3 core
beside it, so the core is the real one and nothing has to be re-encoded.
If the file has TrueHD but no AC-3 track, decode the TrueHD track to AC-3 with ffmpeg (pick the correct audio
index for 0:a:N), for example:
    ffmpeg -i input.mkv -map 0:a:0 -c:a ac3 -b:a 640k -ac 6 compat.ac3
Remux the original MKV streams plus compat.ac3 into one MKV (e.g. mkvmerge), then reference TrueHD with
track= and the new AC-3 with merge-ac3-track= in the meta file.

TrueHD + AC-3 core merge (elementary streams):
- merge-ac3-file    Path to an external classic AC-3 file to interleave with a standalone TrueHD (.thd) stream.
                    Example: A_MLP, "audio.thd", merge-ac3-file="compat.ac3"

Additional parameters for video tracks:
- timeshift         The same option listed under audio. It shifts a video track as well,
                    which is what a stream taken from another source needs.
- fps               The number of frames per second. If not defined, the value
                    is auto detected from the source stream or container
                    metadata (e.g. MKV default_duration, MP4 timescale), or
                    from the times of its pictures in a TS, an M2TS or a
                    Blu-ray playlist. If none of them gives it, it defaults
                    to 25.
- delPulldown       Remove pulldown from the track, if it exists. If the
                    pulldown is present, the FPS value is changed from 30 to 24.
- ar                Override video aspect ratio: 1:1, 4:3, 16:9 or 2.21:1.

)help"
        R"help(Additional parameters for H.264 video tracks:
- level             Overwrite the level in the H264 stream. Do note that this
                    option only updates the headers and does not reencode the
                    stream, which may not meet the requirements for a lower 
                    level.
- insertSEI         If the original stream does not contain SEI picture timing,
                    SEI buffering period or VUI parameters, add this data to
                    the stream. This option is recommended for BD muxing.
- autoSEI           The same as insertSEI.
- forceSEI          Add SEI picture timing, buffering period and VUI parameters
                    to the stream and rebuild this data if it already exists.
- contSPS           If the original video doesn't contain repetitive SPS/PPS,
                    then SPS/PPS will be added to the stream before each key
                    frame. This option is recommended for BD muxing.
- subTrack          Selects one half of a track that carries two streams.
                    tsMuxeR always splits such a track into its two parts.
                    For a combined AVC/MVC track, 1 is the MVC part and 2 is
                    the AVC part. For a dual layer Dolby Vision track, 1 is
                    the base layer and 2 is the enhancement layer. The two
                    cases do not number their parts the same way.
- secondary         Mux as secondary video (PIP), shown over the main video, in
                    step with it, where the pip options place it. On a Blu-ray
                    disc that is not UHD, a PIP video other than up to 720x480
                    (720x576 on a 25 Hz disc), progressive, at the main video's
                    rate is muxed with a warning.
- pipCorner         Corner for PIP video. Allowed values: "TopLeft","TopRight",
                    "BottomRight", "BottomLeft". 
- pipHOffset        PIP window horizontal offset from the corner in pixels.
- pipVOffset        PIP window vertical offset from the corner in pixels.
- pipScale          PIP window scale factor. Allowed values: "1", "1/2", "1/4",
                    "1.5", "fullScreen".
- pipLumma          Luma key of the PIP window, always on: pixels with a luma
                    from 0 up to this value (0-255, 3 if not given) are
                    transparent.

Additional parameters for HEVC video tracks:
- level             Overwrite the level in the HEVC stream, for example
                    level=5.1. Like the H.264 option of the same name this only
                    rewrites the headers and does not reencode, so a level lower
                    than the stream actually needs will not be met. Raising it
                    is safe, since a higher level is a superset of a lower one.
                    Written to every VPS and SPS.
- hdr10-override    UHD Blu-ray only. For a stream that says SDR: the disc
                    marks it as HDR10 in its playlist, clip information and
                    index. The picture is not changed, so a player switches
                    the screen to HDR while the picture is coded for SDR; a
                    warning says so. Ignored, with a warning, for any other
                    output. A stream that is already HDR10, HDR10+ or Dolby
                    Vision is marked as it is.

Additional parameters for PG and SRT tracks:

- video-width       The width of the video in pixels.
- video-height      The height of the video in pixels.
- default           Mark this track as the default. Used for Blu-ray, and written as the
                    Matroska default flag when the output is MKV. Without it the first track
                    of each type is the default.
                    Allowed values are "all" (or yes, 1, true, on) which causes
                    all subtitles to be shown, and "forced" which shows only
                    elements marked as "forced" in the subtitle stream. They
                    are read in any case; any other value is refused.
                    "default" with no value is the same as "all".
                    "none", and also no, 0, false and off, mean this track is NOT
                    the default. Put it on every track of a type to say that the
                    type has no default at all: with nothing said either way, the
                    first track of each type becomes the default.
- track-name        Track name, MKV output only. Shown by players in the track list.
                    Put it in quotes when it has a comma: track-name="Director, commentary".
- forced, hearing-impaired, visual-impaired, text-descriptions, original, commentary
                    Matroska track flags, MKV output only: forced subtitles, made for the
                    hearing or the visually impaired, text descriptions of the picture,
                    the original language, commentary. =1 (or the name alone) sets the
                    flag, =0 clears it. A Matroska source's own flags are kept otherwise.
- enabled           MKV output only: enabled=0 (or =no) marks the track as one a player
                    does not play (FlagEnabled 0). Every track is enabled otherwise.
- timeshift         The same option listed under audio: it shifts a subtitle
                    track as well.
- fps               Video fps. A text subtitle is drawn at this rate. A PGS
                    track of another file than the video's has its times
                    scaled from the rate of its display sets to this one; a
                    PGS track of the video's own file keeps the times of its
                    video and is marked
                    with this rate. A PGS track takes the PGS frame rates only.
- 3d-plane          Defines the number of the '3D offset track' which is placed
                    inside the MVC track. Each message has an individual 3D
                    offset. This information is stored inside 3D offset track.
                    A whole number from 0 up to one less than the planes of the
                    MVC track (3d-pg-planes in its listing), or 255 for none.

Additional parameters for SRT tracks:

- font-name         Font name to render.
- font-color        Font color, defined as a hexadecimal or decimal number.
                    24-bit long numbers (for instance 0xFF00FF) define RGB
                    components, while 32-bit long ones (for instance
                    0x80FF00FF) define ARGB components.
- font-size         Font size in pixels: a whole number from 1.
- font-italic       Italic display text.
- font-bold         Bold display text.
- font-underline    Underlined text.
- font-strike-out   Strikethrough text.
- font-charset      Font character set (numeric). Allows selection of a specific
                    character set for font rendering.
- bottom-offset     Distance from the lower edge while displaying text. Text
                    subtitles only: a PGS line does not use it.
- font-border       Outline width: a number from 0. Also on a PGS line whose
                    pictures are scaled: an outline of that width around them.
- fadein-time       Time in seconds for smooth subtitle appearance, for
                    example 0.25.
- fadeout-time      Time in seconds for smooth subtitle disappearance, for
                    example 0.25.
- line-spacing      Interval between subtitle lines: a number from 0. Default
                    value is 1.0.
- keep-text         Keep the subtitles as text instead of drawing them into
                    pictures: each one is copied with its text, its tags and
                    its own start and end. For Matroska output, and for a
                    demux, which then writes an SRT file; ASS, SSA and WebVTT
                    subtitles from a Matroska file are written as .ass, .ssa
                    and .vtt files instead, in their own form. Other outputs
                    draw the subtitles as usual, with a warning, which needs
                    video-width, video-height and fps. A text track can be
                    given on two lines, one with keep-text and one without:
                    the output then has it as text and drawn into pictures.
- save-srt          save-srt="name.srt": while the subtitles are drawn into
                    pictures, also write them as text to that SRT file
                    (UTF-8, numbered from 1), as a demux with keep-text would.
                    The file takes its name when the job has succeeded.
                    Ignored, with a warning, on a line with keep-text.
- fonts-dir         fonts-dir="folder": a folder of fonts that ASS and SSA
                    subtitles drawn with libass may use, besides the fonts
                    attached to the file and those installed in the system.
- keep-textst       With keep-text into a Matroska file: keep Blu-ray text
                    subtitles as TextST (S_HDMV/TEXTST). Without it they are
                    written as SRT.
- forced-pictures   A PGS track only: take the forced pictures of the track
                    alone, the ones a disc player shows with subtitles off.
                    Each is written complete on its own.
- no-forced-track   A Matroska output and a demux write the forced pictures
                    of a PGS track that has such pictures and others also as
                    a track of their own with the forced flag, or as
                    <name>.forced.sup, beside the whole track; and those of
                    a track of DVD subtitles kept as it is the same way, as
                    <name>.forced.sub and .idx in a demux. This leaves that
                    track or those files out.
- ass-as-srt        Draw ASS and SSA subtitles as plain text with the font
                    parameters above, as SRT subtitles are drawn, instead of
                    with libass. Without it, ASS and SSA subtitles drawn into
                    pictures are drawn with libass, as their script says, and
                    the font parameters above do not apply to them.

tsMuxeR supports additional tags inside SRT tracks. The syntax and parameters
coincide with HTML: <b>, <i>, <u>, <strike>, <font>, also written <bold>,
<italic> and <underline>; <f> or <force> marks the text as forced. Default
relative font size (used in these tags) is 3. A tag in braces such as {\an8}
({\an1} to {\an9}, or {\a1} to {\a11}) places the subtitle; every other tag in
braces, {\pos} too, is left out of the picture. For example:

<b><font size=5 color="deepskyblue" name="Arial"><u>Test</u>
<font size= 4 color="#806040">colored</font>text</font>
</b>

)help"
        R"help(Global additional parameters are placed in the first line of the META file,
which must begin with the MUXOPT token.
All parameters in this group start with two dashes:

--no-pcr-on-video-pid Allocate a separate PID for PCR and do not use the existing
                      video PID. Activated automatically for BD and AVCHD muxing,
                      and for a mux without video.
--new-audio-pes       Use bytes 0xfd instead of 0xbd for AC3, True-HD, DTS and
                      DTS-HD. Activated automatically for BD and AVCHD muxing.
--no-hdmv-descriptors Use ITU-T H.222.0 | ISO/IEC 13818-1 descriptors instead of
                      HDMV descriptors. Not activated for BD or AVCHD muxing.
--vbr                 Use variable bitrate. This is the default mode, so on its
                      own the word changes nothing.
--minbitrate          Sets the lower limit of the muxing rate, in kbps. If the
                      streams together come to less, null packets are inserted
                      to make up the difference. Works with --maxbitrate only:
                      alone it has no effect, and beside --bitrate, which pads
                      to its own rate, it is ignored with a warning.
--maxbitrate          Set a ceiling on the muxing rate, in kbps. The stream is
                      paced so it never asks to be read faster than that. The
                      rate counts the transport stream. In an .m2ts file and on
                      a disc the 4-byte timestamp of each packet is not counted,
                      as in the Blu-ray read rate, so the same number allows
                      about 2 percent more there than with --bitrate. For a
                      fixed rate use --bitrate instead. A --bitrate or
                      --minbitrate above it is lowered to it, with a warning.
                      Must be above 90.
--cbr                 Ask for a fixed bitrate. The rate comes from --bitrate, so
                      --cbr on its own does nothing. --vbr and --cbr ask for
                      opposite things: given both, a warning says so, and
                      --bitrate decides as always.
--bitrate             Set a fixed bitrate in kbps, so --bitrate=35000 means
                      35 Mbps. This sets both the minimum and the maximum to
                      that value. Where the streams need less, NULL packets pad
                      the difference; where they need more, the data waits for
                      the rate, and a warning counts the pictures that arrive
                      after they are due. The rate counts everything written,
                      in an .m2ts file and on a disc the timestamp of each
                      packet too. Must be above 90.
--vbv-len             The  length  of the  virtual  buffer  in milliseconds.  The
                      default value  is 500.  Typically, this  option  is used
                      together with --cbr. The parameter is similar to  the value
                      of vbv-buffer-size  in  the  x264  codec,  but  defined in
                      milliseconds instead of kbit.
--no-asyncio          Do not  create  a separate thread  for writing. This option
                      also disables the FILE_FLAG_NO_BUFFERING flag on Windows
                      when writing.
                      This option is deprecated.
--auto-chapters       Insert a chapter every <n> minutes. Used only in BD/AVCHD
                      mode.
--custom-chapters     A semicolon delimited list of hh:mm:ss.zzz strings,
                      representing the chapters' start times. On a disc the
                      title always begins with a chapter: when the list has no
                      time at the start, a mark is added there, so 5;10 gives
                      three chapters.
--chapters-file       Read the chapter list from a file instead. Two formats are
                      accepted and are told apart by what is in them: the simple
                      text form, with CHAPTER01= and CHAPTER01NAME= lines, and
                      Matroska XML as mkvextract writes it. Unlike
                      --custom-chapters these carry the chapter NAMES, which
                      Matroska output then keeps.
--no-chapters         Do not take over the chapters of the source. A Matroska
                      output then has none, and a demux writes no chapter
                      files. Chapters given with --custom-chapters or
                      --chapters-file still go into a Matroska output.
                      A disc takes no chapters from the source in any case:
                      give them with --custom-chapters, --chapters-file or
                      --auto-chapters (the GUI writes the source's chapters
                      into --custom-chapters itself).
--demux               Run in demux mode : the selected audio and video tracks are
                      stored as separate files. The output name must be a folder
                      name. All selected effects (such as changing the level of
                      a H264 stream) are processed. When demuxing, certain types
                      of tracks are always changed :
                      - Subtitles in a Presentation Graphic Stream are converted
                        into sup format.
                      - PCM audio is saved as WAV files.
                      Each file is named after its source and track, then DELAY
                      <n>ms where the track starts away from the video (a sound
                      track also DELAY 0ms where it starts with it), then an
                      extension for its kind: .264 H.264, .mvc MVC, .hevc HEVC,
                      .vvc VVC, .vc1 VC-1, .mpv MPEG-2, .obu AV1, .ivf VP8 and
                      VP9; .ac3 AC-3, .ec3 E-AC-3, .ac3+ec3 E-AC-3 with an AC-3
                      core, .thd TrueHD, .ac3+thd TrueHD with its AC-3 core, .dts
                      DTS and DTS-HD, .aac AAC, .mp3 or .mpa MPEG audio, .wav PCM
                      (.w64 with w64), .flac FLAC, .opus Opus, .ogg Vorbis, .wv
                      WavPack; .sup PGS, .srt SRT kept as text, .ass, .ssa and
                      .vtt, and .idx with .sub for DVD subtitles.
--blu-ray             Mux as a BD disc. If the output file name is a folder, a
                      Blu-Ray folder structure is created inside that folder.
                      SSIF files for BD3D discs are not created in this case. If
                      the output name has an .iso extension, then the disc is
                      created directly as an image file.
--blu-ray-v3          As above - except mux to UHD BD discs. A Blu-ray output
                      with an HEVC track is made a UHD disc without it too,
                      and an info line says so.
--avchd               Mux to AVCHD disc.
--cut-start           Where to start, measured from the beginning of the file.
                      Followed by "ms", "s" or "min" (90s, 1.5min), or a clock
                      time (00:01:30).
--cut-end             Where to STOP, measured from the beginning too, not from
                      the end. --cut-end=30s keeps the first 30 seconds.
--cut-pictures=<which> Which pictures of the video a cut keeps. A video that is
                      not encoded again can only begin at a key picture, and
                      the pictures shown just before an end can be made from
                      one shown after it. cover, the default, keeps every
                      picture the cut needs: the video begins at the key
                      picture at or before --cut-start, and on a Blu-ray or
                      AVCHD disc it ends with the last picture decoded before
                      --cut-end. The disc playlist plays only from --cut-start
                      to --cut-end, from the first picture shown at or after
                      each, so no picture outside the cut is shown, and a film
                      cut in two loses no picture between the parts. A TS, M2TS
                      or Matroska output shows up to one group of pictures
                      before the sound at the start, and it ends as with
                      inside: a film cut in two loses a picture between the
                      parts only at a cut exactly on a key picture, the few
                      shown just before it and made from it. inside keeps only
                      the pictures shown inside the cut, as earlier versions
                      did: the video begins at the first key picture at or
                      after --cut-start, and the pictures before that key
                      picture, and those shown just before --cut-end, are in no
                      part. The sound and subtitles start and stop at the cut
                      either way.
--cut-at-key          Start every track of a cut at a key picture of the main
                      video: the picture, the sound and the subtitles all begin
                      there. With --cut-pictures=cover, the key picture at or
                      before --cut-start, so nothing inside the cut is lost;
                      with --cut-pictures=inside, the first one at or after
                      it. Without it, the sound and subtitles begin at
                      --cut-start.
--split-duration      Split the output into several files, with each of them being
                      <n> seconds long. A unit may follow: ms, s, min or h.
--lang-codes=<form>   Which form a language READ from a source is reported in.
                      ISO 639-2 gives twenty languages two codes: terminological
                      is ell, deu, nld, and bibliographic is gre, ger, dut, which
                      is what eac3to shows. Takes source, terminological or
                      bibliographic; terminological is the default and is what
                      earlier versions did. A lang= of three letters reaches the
                      disc exactly as it is typed; a lang= given as a BCP 47 tag
                      (pt-BR) is written as its ISO 639-2 code in this form.
                      Unlike the options below it is a command line argument, not
                      a MUXOPT entry, so that it also applies when listing a file.
--playlist-clips=<how> How the clips of a Blu-ray playlist are muxed. played,
                      the default, takes from each clip only the part its play
                      item plays: from the key picture at or before the point
                      where a player starts to the one at or after the point
                      where it stops. whole takes every clip whole, as earlier
                      versions did. It is a MUXOPT entry and also a command line
                      argument, as --lang-codes is, so that a listing of a
                      playlist gives the lengths and marks of the same parts.
--report=<file>       Write a report of the run to <file>, for a problem report
                      in place of the source itself: the version and system,
                      the command line, the meta file, the size, first bytes
                      and listing of each source, every message with its time,
                      the lines not shown on the screen too, what each track
                      read, used and left out, and what was written. Folders
                      are left out of every path, and the names of files,
                      titles, track names and chapter names are replaced by
                      placeholders such as <source1>.mkv, which keep only their
                      length. A command line argument, not a MUXOPT entry.
--report-keep-names   Keep the names of files, titles, track names and chapter
                      names in the report. The folders are still left out.
--report-full-paths   Keep the folders in the paths of the report, and the
                      names as --report-keep-names does.
--report-frames[=<from>-<to>] With --report: a file beside the report,
                      <file>.frames.tsv, with a line for each PES of a
                      transport stream mux (track, PTS, DTS, size, the packet
                      it begins in, the PCR), and for MPEG-2 video a line for
                      each picture as the decoder's buffer takes it out (how
                      full the buffer is, whether the picture is late). A time
                      range of the output, as h:mm:ss or seconds, keeps it
                      small: a film gives millions of lines.
)help"
        R"help(--languages=<list>    With a source in place of the meta file (tsMuxeR film.mkv
                      out.mkv): take only the sound and subtitle tracks of
                      these languages, for example --languages=deu,eng. An
                      entry is a language as the listing gives it (deu), a
                      language tag of the file (fr-CA, or fr for every French
                      track), or a word of the track's name (VFQ). The video is
                      always taken, and so is a track without a language. On a
                      line of a --batch job list as well.
--scan                tsMuxeR --scan <meta file or source> <output>: the mux is
                      run and nothing is written. The sources are read as in
                      the real run, with every warning it gives, and at the
                      end the files it would write are listed with their
                      sizes, the disc an image of them fits, a report of
                      each H.264, HEVC, MPEG-2 and VC-1 video track (its
                      pictures, groups of pictures, B pictures, cadence and
                      bitrate), checks of the tracks (whether the frame rate
                      is constant, gaps, key frames, HDR, lengths, subtitles,
                      chapters, the bitrate of all tracks against that of the
                      disc), and the warnings of the run once more. With
                      --json before it the numbers are a JSON document. The
                      output is named as for the mux, and is not touched.
                      The exit code is 7 when the run printed warnings.
--batch               Separate mode: tsMuxeR --batch <job list> [--batch-stop-on-error]
                      Runs a list of jobs one after the other. The job list is
                      a text file in UTF-8 with one job on each line, written
                      as the arguments of a run of its own, for example:
                        "film1.meta" "film1.m2ts"
                        "disc.meta" "D:\out\disc" --report="disc report.txt"
                      Empty lines and lines that begin with # are passed over.
                      Each job runs as a process of its own, so a job that
                      fails leaves the next ones as they are; a summary at the
                      end says how each job ended. The exit code is 0 when
                      every job is done, and 6 when one failed or was not run.
                      A batch that is asked to stop passes the request on to
                      the job that runs, starts no other, and ends with 4.
                      --batch-stop-on-error ends the batch at the first job
                      that fails.
--make-sample         Separate mode: tsMuxeR --make-sample [options] <source> <out.zip>
                      A part of a source to attach to a problem report in place
                      of the source itself: its bytes copied as they are, from
                      a place where a reader can begin, with the headers a
                      reader needs. The zip holds the sample, the report of this
                      run and, with --add-report, the report of the job that
                      went wrong, and stays under 25 MB. The names are replaced
                      as in every report: the sample is source1.<ext> in it.
                      Options for this mode:
                        --from-start     the start of the source (the default)
                        --from-end       its end
                        --at=<time>      around this time of the source, as
                                         h:mm:ss or seconds. Not for an MP4
                                         file or a video stream on its own.
                        --title=<n>      with a Blu-ray disc folder or image as
                                         the source: the title of that number
                                         in its listing, or main. A playlist
                                         may be the source as well. The sample
                                         is of the clip the title plays first,
                                         last, or at the time of --at, and the
                                         playlist and that clip's information
                                         file go into the zip with it.
                        --size=<MB>      the size of the sample, 1 to 24 (20)
                        --add-report=<file>  a report written with --report
                        --report-keep-names  keep the names, also the title and
                                         the track and chapter names of a
                                         Matroska file, which are blanked
--keep-editions       Matroska output only, from one Matroska file: keep its
                      chapters exactly as they are, every edition of them and
                      every link to another file, and its segment identity
                      (SegmentUID, PrevUUID, NextUUID), so that ordered editions
                      and linked files still work after a remux. The file is
                      read as it is stored, not as its ordered edition plays it.
                      Remux each file of a linked set this way. Not with a join,
                      a cut, a split, --custom-chapters, --chapters-file or a
                      .webm output.
--title               Matroska output: the title of the file. Without it a
                      Matroska source's own title is kept.
--split-chapters      Split the output at the chapter marks the source carries,
                      so each file begins at a chapter. Takes no value. A
                      Blu-ray playlist's marks and a Matroska's own chapter
                      list are both used; a source with neither splits nothing.
                      As with the other two, a split happens at the first key
                      frame at or after the mark, never in the middle of a
                      picture.
--split-size          Split the output into several files of about the given
                      size each: a part ends at the first key picture after the
                      size is reached, so it can be larger by up to one group of
                      pictures. KB, KiB, MB, MiB, GB, GiB, TB
                      and TiB are accepted as size units, and K, M, G and T as
                      KB, MB, GB and TB.
                      Matroska output is split by all three the same way, into
                      name.split.1.mkv, name.split.2.mkv and on. Each part starts
                      at time zero and carries the chapters that fall into it.
                      Not with a merged dual layer Dolby Vision or 3D track.
--right-eye           Use base video stream for right eye. Used for 3DBD only.
--dv-profile          Matroska output only, and only for a dual layer Dolby Vision
                      source. 7 (the default) carries the disc as it is: profile 7,
                      both layers. 8.1 converts the Dolby Vision metadata so the file
                      plays as single layer profile 8.1, which many more devices
                      accept, while the disc's enhancement layer still travels inside
                      the track where decoders skip it, and the disc's OWN metadata is
                      attached beside it so the two layers can be separated again
                      exactly. The file is therefore NOT smaller than a profile 7 one;
                      that is the price of being able to rebuild the disc from it.
                      8.1 needs the libdovi library (dovi.dll on Windows) beside
                      tsMuxeR. It is published for 64 bit Windows; other platforms
                      build it from source. Without it the option is refused before
                      muxing starts. The published dovi.dll needs Windows 8 or
                      newer, so on Windows 7 this option may not work; that is a
                      limit of the library build, not of tsMuxeR.
--ffmpeg              Blu-ray output: the ffmpeg to use for a single layer Dolby
                      Vision track (profile 8 with an HDR10 base) of a Matroska,
                      MP4 or transport stream file. A disc player takes Dolby
                      Vision from two layers, so the second layer of such a
                      track is made: a black picture of 1920x1080 for each
                      picture of the film, with the Dolby Vision data of that
                      picture. ffmpeg is asked for that one picture only;
                      nothing of the film is encoded again.
                      Without this option an ffmpeg beside tsMuxeR or on the
                      search path is taken. tsMuxeR does not ship ffmpeg. The
                      libdovi library is needed as well. Where one of them is
                      missing, the track is written as one stream, as before,
                      and a line says what was missing.
--no-dv-layer         Blu-ray output: write a single layer Dolby Vision track as
                      the one stream it is. It plays as HDR10 on a disc player.
--convert-audio       Blu-ray and AVCHD output: convert every sound track a disc
                      does not carry (AAC, MP3, MP2, Opus, Vorbis, FLAC, ALAC,
                      WavPack, LPCM at a rate a disc has not) by your ffmpeg:
                      --convert-audio=ac3, ac3:<kbit/s>, lpcm,
                      lpcm:<16|24>[:<48|96|192>], as convert= on a track's line,
                      which counts first. ffmpeg is the one --ffmpeg names, else
                      one beside tsMuxeR or on the search path; tsMuxeR does not
                      ship ffmpeg.
--convert-stereo      With --convert-audio: only makes each converted track stereo;
                      both adds a stereo track beside each converted track of more
                      channels.
--dv-layer-picture    Blu-ray output: the picture of a made second layer, as a
                      file, in place of one made by ffmpeg: an HEVC stream of one
                      key picture, Main 10, 1920x1080, marked as PQ with chroma
                      sample location 2.
)help"
        R"help(--start-time          Timestamp of the first video frame. May be defined as 45 kHz
                      clock (just a number) or as time in hh:mm:ss.zzz format.
                      If not set, muxing starts at 600 s (27000000 ticks). For every
                      output except plain *.ts, values below 524280 ticks (11.65 s)
                      are raised to 524280: below that point Blu-ray players cannot
                      navigate back to the start of the disc (their 32-bit 45 kHz
                      registers underflow). On a plain *.ts it can be as low as 0;
                      below --vbv-len the decoder gets less time to fill its buffer,
                      and where the first decoding time would fall below 0 the start
                      is raised by that much, with a warning.
--mplsOffset          The number of the first MPLS file.  Used for BD disc mode.
--m2tsOffset          The number of the first M2TS file.  Used for BD disc mode.
--insertBlankPL       Add an additional short playlist. Used for cropped video
                      muxed to BD disc.
--blankOffset         Blank playlist number, 0 to 1999, 1900 if not set. Its clip
                      gets the same number, so it must differ from --mplsOffset
                      and from the main title's clips (from --m2tsOffset on, one
                      a part when the output is split).
--no-navigation       Disc folder output: writes the clips, the clip information
                      and the playlists of the title without index.bdmv and
                      MovieObject.bdmv, for adding the title to a disc whose
                      navigation is made elsewhere. Not for an .iso output.
--label               Disk label when muxing to ISO.
--meta-dir            Blu-ray: the disc's title and the pictures a player such as
                      the PS3 shows, from this folder: bdmt_eng.xml and the like,
                      with the pictures they name (BDMV/META/DL of a disc). Without
                      it, a disc muxed from a Blu-ray disc keeps that disc's own.
                      --meta-dir=none writes none.
--extra-iso-space     Allocate extra space in 64K units for ISO metadata (file
                      and directory names). Normally, tsMuxeR allocates this space
                      automatically, and for a split it counts the parts from the
                      split size, the split length or the chapters. A split it
                      cannot count, such as --split-duration on a source that
                      states no length, may need this option. When the space is
                      too small, the mux ends with a message saying so.
--constant-iso-hdr    Generates an ISO header that does not depend on the program
                      version or the current time. Not meant for normal usage.
--disc-size           Fit-to-disc guard for BD/ISO output. Aborts before muxing if
                      the estimated image will not fit the target disc. Accepts the
                      keywords bd25/bd50/bd100/bd128, or a byte count with an optional
                      k/m/g (decimal) or ki/mi/gi (binary) suffix (e.g. 25000000000,
                      24g, 23gib), or the sectors of the disc with an s behind them
                      (e.g. 24438784s, the "Free Sectors" a burning program shows).
--allow-extra-tracks  Write more than 32 tracks of one kind to a Blu-ray disc,
                      with a warning. Some players show the tracks past the
                      32nd, others leave them out. A playlist still holds at
                      most 255 tracks of one kind; more are refused.
--allow-oversize      With --disc-size, downgrade an over-capacity overrun from a
                      hard error to a warning and build the (oversized) image anyway.
--layer-break-guard   Dual-layer safety padding for ISO output: place <n> megabytes
                      of zero-filler AFTER the BD-R/RE DL layer break (the start of
                      layer 1, where physical discs are defect-prone), plus a sixteenth
                      of it (at least 4 MB) before it, so no file data sits on those
                      sectors. The crossing file (usually the movie) stays logically
                      contiguous and plays without a pause. 0 aligns to the break without
                      filler. Without this option, an ISO image whose data crosses a
                      layer break gets 288 MB after it and 18 MB before it (306 MB),
                      as a burnt dual-layer disc often reads badly at the layer
                      change and a player then stalls there. An image that would not
                      fit the disc with that guard is written without it, with a
                      warning. Not with --inner-only, which pads in its own way.
--no-layer-break-guard  ISO output: leave out the guard an image crossing a layer
                      break gets by default. A guard given with --layer-break-guard
                      is still written.
--layer-break-guard-before  Optional: size the BEFORE-break zone (MB) on its own instead
                      of a sixteenth of --layer-break-guard (at least 4 MB), making the
                      guard symmetric or custom.
                      Use when a disc is also defect-prone just before the layer break.
--layer-break-lbn     Layer break sector(s) for --layer-break-guard, in 2048-byte LBA
                      sectors = the disc's TOTAL sectors / number of layers.
                      WRITE THE NUMBER WITH NO GROUPING. A comma SEPARATES VALUES here and
                      is NOT a thousands separator: 12,219,392 is refused, and a list of
                      small numbers such as 12,219 is read as breaks at sectors 12 and 219,
                      with a warning, as the guard would land in the middle of your data.
                      Write 12219392.
                      One value for BD-R/RE DL, a list for BDXL: 100GB has 2 breaks
                      (Free/3 and 2*Free/3), 128GB has 3. Examples, with the Free Sectors
                      each was worked out from:
                        --layer-break-lbn=12219392
                              BD-R DL 50GB, 24438784 sectors, 2 layers. This is the default
                        --layer-break-lbn=16292864,32585728
                              BD-R XL 100GB, 48878592 sectors, 3 layers
                        --layer-break-lbn=15625216,31250432,46875648
                              BD-R XL 128GB, 62500864 sectors, 4 layers
                      Those three are FULL capacities. A disc formatted with defect
                      management reports less, 47305728 for 100GB say, and then the breaks
                      are different: work them out from what your own disc reports.
                      Read the total from the disc's FULL formatted capacity (ImgBurn
                      "Free Sectors"), NOT a partial/POW value (which gives a wrong break).
--inner-only          ISO output: keep the data on the inner part of every layer
                      and fill the outer edge of the disc with zeros, where discs
                      burn worst. Needs --disc-size (and --layer-break-lbn for a disc
                      whose breaks differ from its size's). The disc is muxed into a
                      folder beside the image first, <name>.tsmuxer-inner-<number>,
                      and the image is then laid out from it as --bdmv-to-iso
                      --inner-only --3d-single-copy --original-order lays it out, so
                      the drive needs room for both while it runs. The folder is
                      removed at the end; it is kept as an ordinary Blu-ray folder,
                      <name>.tsmuxer-inner, only when the finished image does not fit
                      the disc: one for each image, as a later run whose image does
                      not fit either puts its disc in that place (where it cannot, in
                      a folder of its own, which the run names). Replaces
                      --layer-break-guard (a line with both is refused). Each
                      layer holds an even share at the centre of the disc; only the
                      breaks at the outer edge (the 1st and 3rd) are padded. A single
                      layer disc has nothing to pad.
--bdmv-to-iso         Separate mode: tsMuxeR --bdmv-to-iso [options] <BDMV_folder> <out.iso>
                      The folder can also be a disc image, read without mounting it.
                      A folder whose .m2ts or .ssif files cannot be read is refused.
                      Wrap an existing BDMV folder into a UDF 2.50 BD-ROM ISO byte-for-byte
                      - no re-mux, no re-numbering - so BD-J menus and
                      all clip/playlist references stay valid, while applying the
                      dual-layer guard band. The navigation files are written first, at
                      the start of layer 0, then the largest .m2ts, so the main title
                      straddles the layer break and gets the guard.
                      Options for this mode:
                        --layer-break-guard=<MB>         see above
                        --layer-break-guard-before=<MB>  see above
                        --no-layer-break-guard           see above
                        --layer-break-lbn=<s[,s...]>     see above
                        --disc-size=<size>  The target disc, as in a MUXOPT line: bd25, bd50,
                              bd100, bd128, bytes, or its total sectors with an s behind them
                              (24438784s). Read the sectors from
                              the disc's FULL formatted capacity. Needed by --inner-only, used to
                              decide whether a file fits after the break, and used to CHECK THE
                              RESULT: with it, the build is refused up front when the payload plus
                              the guard cannot fit, and the finished image is measured against the
                              disc before the run ends. Without it neither check can run, and the
                              log says so.
                        --allow-oversize  Report an over-capacity image as a warning instead of
                              refusing, and build (or keep) it anyway.
                        --keep-extra-files  Copy EVERYTHING in the source folder, not just
                              BDMV, CERTIFICATE and AACS. Without this, anything else at the
                              top level is skipped with a "skipping ..." line: helper folders
                              from ripping tools, cover art, and also the companion asset
                              folders some discs place beside BDMV for their BD-J features.
                              If your source has such folders and you want a faithful image,
                              use this.
                        --3d-single-copy  Store a 3D disc's video once instead of twice: the
                              base view, the dependent view and the .ssif all point to the same
                              sectors, as on the source disc. Without it the video is written
                              twice and a 3D disc from a BD50 does not fit back onto one.
                        --inner-only  Keep the payload on the inner tracks of every layer and
                              pad each layer's outer rim with zeros, where discs burn worst.
                              Each layer holds an even share of the payload at the centre of
                              the disc. Multi-layer discs run from the centre out on layer 0,
                              back in on layer 1, out again on layer 2, so only the 1st and
                              3rd breaks are at the edge and padded; the 2nd, at the centre,
                              is not. Requires --disc-size. A single layer disc has
                              nothing to pad and is written as without it.
                        --constant-iso-hdr  An image header that does not depend on the
                              program version or the current time, as in a MUXOPT line.
                        --original-order  Write the streams in disc order instead of the
                              largest .m2ts first (the navigation files still come first).
                              Better for seamless branching titles, whose many segments
                              should stay physically close to their playback order.
                        --no-layer-fit  Do not move a file that would cross the layer break to
                              start after it; split it instead.
                        --label=<string>  Volume label for the image; Blu-Ray when not given.
                        --meta-dir=<folder>  The disc's title and pictures from this folder, in
                              place of the folder's own BDMV/META/DL; none leaves them out.
                        --extra-iso-space=<64K blocks>  More room for the file system, on
                              top of what is counted from the folder's files and names.

Exit codes: 0 done; 1 the command line or the meta file is wrong; 2 a source
cannot be read or is not supported; 3 the output cannot be written; 4 the run
was stopped on request; 5 an error inside the program; 6 --batch: a job failed
or was not run; 7 --scan: the run would end well, and warnings were printed.
Ctrl+C in a terminal ends the program as the system does, without a code of
tsMuxeR's own.
)help";
    LTRACE(LT_INFO, 2, help);
}

#ifdef _WIN32
#include <shellapi.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

// Why the folder dir cannot take a new file (and, with folders, new folders) of this program, asked of the system
// without writing; empty when it can, or when the system does not say
static std::string whyNotWritable(const std::filesystem::path& dir, [[maybe_unused]] const bool folders)
{
#ifdef _WIN32
    // A folder's attributes say nothing about it: one marked read-only takes new files. The folder is opened for
    // adding to it, which the system (on a network drive the server) allows or refuses by its rights and its drive.
    const HANDLE h = CreateFileW(dir.c_str(), FILE_ADD_FILE | (folders ? FILE_ADD_SUBDIRECTORY : 0),
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h != INVALID_HANDLE_VALUE)
    {
        CloseHandle(h);
        return {};
    }
    const DWORD error = GetLastError();
    if (error == ERROR_ACCESS_DENIED)
        return utf8Path(dir) + ": access is denied";
    if (error == ERROR_WRITE_PROTECT)
        return utf8Path(dir) + " is on a drive that cannot be written";
    return {};
#else
    if (access(dir.c_str(), W_OK | X_OK) != 0)
        return utf8Path(dir) + ": " + std::strerror(errno);
    return {};
#endif
}

// ** A SCAN SAYS WHEN THE OUTPUT IS A LINK THAT IS NOT WRITTEN THROUGH. ** The run ends at such a link before it
// writes (saveSrtLinkRefused); a scan, which is pointed at a name of its own, did not ask and said "Scan: no
// warnings." It asks of the output as given and refuses with the run's line. Not for a split, which is never
// written through a link: the run does not ask there either.
static void scanRefusesLink(const std::string& given, const bool file, const bool split)
{
    if (!file || split)
        return;
    std::string shownName = given;
#ifdef _WIN32
    std::replace(shownName.begin(), shownName.end(), '/', '\\');
#endif
    if (std::string why; saveSrtLinkRefused(given, why))
        throw OutputError(saveSrtLinkRefusedLine("The output", shownName, why));
}

// ** A SCAN SAYS WHEN THE OUTPUT'S FOLDER CANNOT BE WRITTEN. ** The mux makes the folders of its output and is refused
// at its start where it cannot: a folder that cannot be written (a read-only drive, a container's volume mounted
// read-only, a user without rights in it), a file in the path. A scan writes nothing, so nothing tried, and it said
// "Scan: no warnings." It asks the system now, without writing, whether the nearest folder of the output that is there
// takes what the run makes in it, and refuses as the mux does. file: the output is a file, else a folder of files.
static void refuseUnwritablePlace(const std::string& given, const bool file, const bool split = false)
{
    scanRefusesLink(given, file, split);
    const std::filesystem::path out = fsPath(given);
    std::filesystem::path dir = file ? out.parent_path() : out;
    if (dir.empty())
        dir = ".";
    std::error_code ec;
    bool folders = false;  // folders are made in it: of the path, or of the disc or demux folder
    while (!std::filesystem::exists(dir, ec))
    {
        folders = true;
        if (!dir.has_parent_path() || dir.parent_path() == dir)
        {
            if (dir.is_relative() && !dir.has_root_name())
                dir = ".";  // the first folder of a relative path is made in the current one
            break;
        }
        dir = dir.parent_path();
    }
    if (!std::filesystem::exists(dir, ec))
        THROW(ERR_OUTPUT, "The output " << given << " cannot be written: " << utf8Path(dir) << " is not there.")
    if (!std::filesystem::is_directory(dir, ec))
        THROW(ERR_OUTPUT,
              "The output " << given << " cannot be written: " << utf8Path(dir) << " is a file, not a folder.")
    if (const std::string why = whyNotWritable(dir, folders || !file); !why.empty())
        THROW(ERR_OUTPUT, "The output " << given << " cannot be written: " << why << ".")
}

// Wrap an existing BDMV folder into a burnable UDF 2.50 BD-ROM ISO byte-for-byte (works with any
// unencrypted BDMV, authored or copied; a folder of still encrypted clips is refused), applying the dual-layer
// guard band. No re-mux, no re-numbering - so BD-J menus and every clip/playlist
// reference stay valid. The navigation files come first, at the start of layer 0; then the largest .m2ts (the main
// movie), so it straddles the ~25 GB physical layer break and gets the guard band; the rest fill layer 1. Skips
// MakeMKV helper folders.
// Read one PCR (90 kHz base units) from an .m2ts file near the given byte offset, scanning up to
// ~7.7 MB of source packets backward (dir=-1) or forward (dir=+1). Used to translate a guard pad's
// position inside a stream file into an approximate playback time.
static bool findM2tsPcrNear(const string& fileName, const int64_t startOffset, const int dir, uint64_t* pcrOut)
{
    File f;
    if (!f.open(fileName.c_str(), File::ofRead))
        return false;
    constexpr int UNIT = 192;  // m2ts source packet: TP_extra_header(4) + TS packet(188)
    constexpr int64_t MAX_SCAN = 40000;
    int64_t packet = startOffset / UNIT;
    if (dir < 0 && packet > 0)
        --packet;
    uint8_t u[UNIT];
    for (int64_t k = 0; k < MAX_SCAN && packet >= 0; ++k, packet += dir)
    {
        if (f.seek(packet * UNIT, File::SeekMethod::smBegin) != packet * UNIT)
            break;
        if (f.read(u, UNIT) != UNIT)
            break;
        if (u[4] != 0x47)
            continue;  // TS sync byte
        const int afc = (u[4 + 3] >> 4) & 0x3;
        if (afc != 2 && afc != 3)
            continue;  // no adaptation field
        if (u[4 + 4] < 7 || !(u[4 + 5] & 0x10))
            continue;  // adaptation field too short or no PCR_flag
        *pcrOut = (static_cast<uint64_t>(u[4 + 6]) << 25) | (static_cast<uint64_t>(u[4 + 7]) << 17) |
                  (static_cast<uint64_t>(u[4 + 8]) << 9) | (static_cast<uint64_t>(u[4 + 9]) << 1) | (u[4 + 10] >> 7);
        f.close();
        return true;
    }
    f.close();
    return false;
}

// The playback position, read so that one odd spot cannot mislead it. A single PCR read near a pad boundary can land
// in a small block with a foreign timeline (measured on a UHD stream: one spot answered a time a minute after the
// film's), so sample several offsets spread over ~32 MB and take the median; an isolated
// stray block cannot win a median.
static bool findM2tsPcrMedian(const string& fileName, const int64_t offset, const int dir, uint64_t* pcrOut)
{
    // spread of a few MB: wide enough to step over a stray block (a measured one was under
    // 256 KB), narrow enough that the median stays within seconds of the true position
    static constexpr int64_t SPREAD[] = {0, 512 * 1024, 1024 * 1024, 2 * 1024 * 1024, 4 * 1024 * 1024};
    std::vector<uint64_t> vals;
    for (const int64_t step : SPREAD)
    {
        const int64_t o = dir < 0 ? offset - step : offset + step;
        if (o < 0)
            continue;
        uint64_t pcr = 0;
        if (findM2tsPcrNear(fileName, o, dir, &pcr))
            vals.push_back(pcr);
    }
    if (vals.empty())
        return false;
    std::sort(vals.begin(), vals.end());
    *pcrOut = vals[vals.size() / 2];
    return true;
}

// Write one 3D group into the image the way a 3D Blu-ray holds it. The base view and the
// dependent view are cut into the chunks their own clip info files name and written alternately,
// dependent chunk first, and the .ssif is then given those same sectors under its own name. The
// video is stored once and all three names resolve to it, so the group costs what the two views
// cost instead of twice that.
//
// The alternation is what creates the pieces. IsoWriter opens a new extent whenever the file being
// written changes, so writing dep, base, dep, base leaves each view holding every other chunk, and
// createInterleavedFile lists them back in that same order.
// dataStartLbn comes back as the sector the group's DATA begins on, which is not where it was
// called: a guard pad placed before the first pair sits in between. The layer break report maps a
// pad to the file it interrupted by sector range, so a range that started before its own pad would
// leave that pad describing itself.
// ** A STOP DURING THE COPY OF AN IMAGE ENDS IT AS A FAILED JOB ENDS. ** The copy of a folder into an image
// (--bdmv-to-iso, and the second step of a mux with --inner-only) was not among the places that look at a stop: Ctrl+C
// or a request to end stopped the program where it stood, and the part of the image written so far stayed under the
// name of the output, as the mux loop once left its own. The copy looks at it now after each block, says so, and the
// unfinished image is removed.
static bool imageCopyStopped()
{
    const int sig = stopSignal();
    if (sig == 0)
        return false;
    LTRACE(LT_ERROR, 2, "The job was stopped by " << stopSignalName(sig) << " before it was finished.");
    return true;
}

static bool writeSsifGroup(IsoWriter* iso, const string& srcRoot, const BdSsifGroup& g, vector<uint8_t>& buf,
                           int64_t& written, const int64_t total, int& lastTenths, int64_t& dataStartLbn)
{
    File baseIn, depIn;
    if (!baseIn.open((srcRoot + "/" + g.baseRel).c_str(), File::ofRead))
    {
        LTRACE(LT_ERROR, 2, "Can't read " << g.baseRel);
        return false;
    }
    if (!depIn.open((srcRoot + "/" + g.depRel).c_str(), File::ofRead))
    {
        LTRACE(LT_ERROR, 2, "Can't read " << g.depRel);
        return false;
    }
    ISOFile* baseOut = iso->createFile();
    ISOFile* depOut = iso->createFile();
    // the image is the output: an entry that cannot be made is about it (exit code 3), not about a source
    if (!baseOut->open(g.baseRel.c_str(), File::ofWrite) || !depOut->open(g.depRel.c_str(), File::ofWrite))
    {
        delete baseOut;
        delete depOut;
        throw OutputError("Can't add " + g.baseRel + " and " + g.depRel + " to the image");
    }

    auto copyChunk = [&](File& in, ISOFile* out, int64_t bytes)
    {
        while (bytes > 0)
        {
            const auto want = static_cast<uint32_t>(
                bytes < static_cast<int64_t>(buf.size()) ? bytes : static_cast<int64_t>(buf.size()));
            if (stopSignal() != 0)
                return false;  // said by the caller (imageCopyStopped)
            const int rd = in.read(buf.data(), want);
            if (rd <= 0)
                return false;
            if (out->write(buf.data(), static_cast<uint32_t>(rd)) < 0)
                return false;
            bytes -= rd;
            written += rd;
            if (total > 0)
            {
                // 99.9 at most, as for the plain files (buildGuardedIso)
                const int tenths = (std::min)(
                    999, static_cast<int>(static_cast<double>(written) / static_cast<double>(total) * 1000.0));
                if (tenths != lastTenths)
                {
                    lastTenths = tenths;
                    cout << tenths / 10 << '.' << tenths % 10 << "% complete" << std::endl;
                }
            }
        }
        return true;
    };

    bool ok = true;
    dataStartLbn = iso->currentImageLBA();
    for (size_t i = 0; ok && i < g.baseChunkBytes.size(); ++i)
    {
        // Any layer break guard is laid down HERE, between one pair and the next, so both views
        // are cut the same way and the alias below can describe them. Without this the pad falls
        // wherever a copy write reaches the zone, which for a chunk larger than the copy buffer is
        // inside a chunk: measured on a six group tree, one view came out with 5 pieces against
        // the other's 4 and the group could not be rebuilt at all.
        iso->padBeforeInterleavedPair(g.depChunkBytes[i] + g.baseChunkBytes[i]);
        if (i == 0)
            dataStartLbn = iso->currentImageLBA();
        // Dependent chunk first. Confirmed on three discs, and invisible in the file sizes: getting
        // it the wrong way round produces an .ssif of exactly the right length with the two views
        // swapped, which no size check would ever catch.
        ok = copyChunk(depIn, depOut, g.depChunkBytes[i]) && copyChunk(baseIn, baseOut, g.baseChunkBytes[i]);
    }
    baseOut->close();
    delete baseOut;
    depOut->close();
    delete depOut;
    baseIn.close();
    depIn.close();
    if (!ok)
    {
        LTRACE(LT_ERROR, 2, "Read error while writing " << g.ssifRel << " from its two views");
        return false;
    }

    // NOTE THE ORDER. createInterleavedFile emits inFile2's piece before inFile1's, so passing
    // (base, dep) is what puts the dependent chunk first and matches the disc.
    return iso->createInterleavedFile(g.baseRel, g.depRel, g.ssifRel);
}

// What the folder to ISO build is given. --bdmv-to-iso reads it from its command line, and a direct mux to an ISO with
// --inner-only from its MUXOPT line: the disc is muxed into a folder first and the image is built from that folder by
// the same code, so both routes give the same image.
struct GuardedIsoOptions
{
    std::string srcRoot;  // the folder that holds BDMV
    std::string outIso;
    int layerBreakGuardMB = -1;
    int layerBreakGuardBeforeMB = -1;
    std::vector<int> layerBreakLbns;
    bool originalOrder = false;
    bool layerFit = true;
    int64_t discCapacitySectors = 0;
    bool keepExtras = false;
    bool singleCopy3d = false;
    bool innerOnly = false;
    bool noLayerBreakGuard = false;  // --no-layer-break-guard: no guard unless one is given
    bool allowOversize = false;
    bool reproducibleHeader = false;  // --constant-iso-hdr
    int extraIsoSpace = 0;            // --extra-iso-space, in 64K blocks, on top of the estimate
    std::string discLabel;
    std::string metaDir;          // --meta-dir: the disc's title and pictures from this folder; "none" for none (#30)
    bool keepTooBigImage = true;  // an image refused by the final size check stays where it was written
    // Set by a mux with --inner-only, which ends with an error of its own when the image fails: an unfinished image
    // removed is said after that error, and not at all when outIso is the temporary name of KeepOldOutput
    bool partOfMux = false;
    bool tempName = false;
    // --bdmv-to-iso over an image that is there: the new image takes the old one's place (KeepOldOutput), before the
    // run says it is complete
    std::function<void()> beforeSuccess;
};

// ** AN OUTPUT A FAILED JOB MADE IS SAID TO BE REMOVED. ** One line, after the error that ended the job: while an
// exception is on its way to main, the line waits there (printRemovedOutputNotes), and a job that ends with a return
// code has said its error already.
static std::vector<std::string>& removedOutputNotes()
{
    static std::vector<std::string> notes;
    return notes;
}

static void noteAfterError(std::string line, const bool afterError = false)
{
    if (afterError || std::uncaught_exceptions() > 0)
        removedOutputNotes().push_back(std::move(line));
    else
        LTRACE(LT_WARN, 2, line);
}

static void noteRemovedOutput(const std::string& name, const bool afterError = false)
{
    noteAfterError("The unfinished output " + name + " was removed.", afterError);
}

// ** A FILE KNOWN TO BE ANOTHER ONE STAYS, AND IS SAID ONCE. ** A failed job removed the file under the name of its
// unfinished output also where another program had put its own file there while the job ran. Where the name is known
// to open another file than the one this program wrote by it (writtenFiles), that file stays now, with one line, said
// once for a name however many clean-ups come to it; where that cannot be told, the file goes, as before. True where
// the file stays; shownName is the name as given, where the caller has it.
static bool keepAnotherFile(const std::filesystem::path& p, const bool afterError = false,
                            const std::string& shownName = {})
{
    const std::u8string u = p.u8string();
    std::string name(u.begin(), u.end());
    if (writtenFiles::madeHere(name) != 0)
        return false;
    if (!shownName.empty())
        name = shownName;
#ifdef _WIN32
    else  // without the prefix of a long path (fsPath)
    {
        std::replace(name.begin(), name.end(), '/', '\\');
        if (strStartWith(name, "\\\\?\\UNC\\"))
            name = "\\" + name.substr(7);
        else if (strStartWith(name, "\\\\?\\"))
            name = name.substr(4);
    }
#endif
    static std::set<std::string> said;
    std::error_code ec;
    const std::filesystem::path full = std::filesystem::absolute(p, ec);
    const std::u8string key = (ec ? p : full).lexically_normal().u8string();
#ifdef _WIN32
    if (said.insert(strToLowerCase(std::string(key.begin(), key.end()))).second)
#else
    if (said.insert(std::string(key.begin(), key.end())).second)
#endif
        noteAfterError("The file " + name + " was not removed: it is not the file this job wrote.", afterError);
    return true;
}

// ** A FILE OF THE JOB THAT IS REMOVED LETS ITS NUMBER GO, ONE THAT STAYS KEEPS IT. ** Removes p, then tells the
// record the result (writtenFiles::removed): a file that went lets its number go, so that a new file given that number
// is not taken for the job's; a file whose removal failed (no right, or on Windows held open) is still the job's at the
// next clean-up of its name.
static bool removeOwnFile(const std::filesystem::path& p, std::error_code& ec)
{
    const bool gone = std::filesystem::remove(p, ec);
    const std::u8string u = p.u8string();
    writtenFiles::removed(std::string(u.begin(), u.end()), gone);
    return gone;
}

// An output that is there is kept until the new one is complete (KeepOldOutput), so the drive needs room for both
static void warnRoomForBoth(const std::filesystem::path& dir, const int64_t estimate)
{
    std::error_code ec;
    const auto space = std::filesystem::space(dir, ec);
    if (!ec && estimate > 0 && static_cast<int64_t>(space.available) < estimate)
        LTRACE(LT_WARN, 2,
               "Warning: the output exists already. It is kept until the new one is complete, so the drive needs "
               "room for both: about "
                   << space.available / 1000000 << " MB are free, and the new output may need about "
                   << estimate / 1000000 << " MB. If the drive fills up, the job stops and the old output stays.");
}

static void printRemovedOutputNotes()
{
    for (const std::string& line : removedOutputNotes()) LTRACE(LT_WARN, 2, line);
    removedOutputNotes().clear();
}

// sizeRefused, when given, comes back true when the finished image was refused because it does not fit the disc
static int buildGuardedIso(const GuardedIsoOptions& opt, bool* sizeRefused = nullptr);
static int buildIsoKeepingOld(GuardedIsoOptions& opt);
static bool endBySignal();
static void markOutputInPlace();

// "100.0% complete" was printed when the sources were read, and a job that then failed, a track found empty, an image
// too big for the disc, had shown it before its error. The progress lines stop at 99.9 percent, and this is printed
// once every final check has passed, right before the job says it has succeeded. A job that fails never shows it.
static void reportJobComplete() { cout << "100.0% complete" << std::endl; }

// The folder in which a run of --inner-only whose image did not fit the disc keeps its disc: <name>.tsmuxer-inner
// beside the image <name>.iso (see keepInnerDisc)
static std::filesystem::path keptInnerDisc(const std::string& image)
{
    const std::filesystem::path out = fsPath(image);
    const std::u8string name = out.stem().u8string() + u8".tsmuxer-inner";
    return (out.has_parent_path() ? out.parent_path() : std::filesystem::path(".")) / std::filesystem::path(name);
}

// ** THE REFUSAL NAMES THE OPTIONS OF THE SAME IMAGE. ** A run of --inner-only whose image did not fit the disc said
// that an image can be made from the kept disc with --bdmv-to-iso, and named no option. Made so, the image is not the
// one a mux lays out: its files are in another order, a 3D disc plays in 2D only, and a label or extra room the job
// gave is not in it. The options that give the image of a mux are named now: those every disc needs, --3d-single-copy
// for a 3D disc, those of the job's own that an image takes, and the size of the disc, with its breaks where the job
// gave breaks.
static std::string sameImageOptions(const bool stereo, const bool label, const bool extraSpace,
                                    const bool constantHeader, const bool breaks)
{
    std::string options = "--inner-only --original-order";
    if (stereo)
        options += " --3d-single-copy";
    std::vector<std::string> own;
    if (label)
        own.emplace_back("--label");
    if (extraSpace)
        own.emplace_back("--extra-iso-space");
    if (constantHeader)
        own.emplace_back("--constant-iso-hdr");
    for (size_t i = 0; i < own.size(); ++i)
        options += (i == 0 ? ", the " : i + 1 == own.size() ? " and " : ", ") + own[i];
    if (!own.empty())
        options += " of this job";
    return options +
           (breaks ? " and the --disc-size and --layer-break-lbn of the disc" : " and the --disc-size of the disc");
}

// ** A KEPT DISC IS NAMED AFTER A RUN THAT SUCCEEDS. ** The disc a refused run kept stayed beside the image when a
// later run of the output made it, and nothing said that it was still there.
static void noteKeptInnerDisc(const std::string& image)
{
    const std::filesystem::path kept = keptInnerDisc(image);
    if (std::error_code ec; std::filesystem::is_directory(std::filesystem::symlink_status(kept, ec)))
    {
        const std::u8string u = kept.u8string();
        LTRACE(LT_INFO, 2,
               "The disc an earlier run of this output kept, as its image did not fit the disc, is still in "
                   << std::string(u.begin(), u.end()) << ". It can be removed when it is no longer needed.");
    }
}

static int bdmvFolderToGuardedIso(const int argc, char** argv)
{
    int layerBreakGuardMB = -1;
    int layerBreakGuardBeforeMB = -1;
    std::vector<int> layerBreakLbns;
    bool originalOrder = false;
    bool layerFit = true;
    int64_t discCapacitySectors = 0;
    int64_t discSizeSectors = 0;  // of --disc-size; --disc-capacity is its older name here, in sectors only
    bool keepExtras = false;
    bool singleCopy3d = false;
    bool innerOnly = false;
    bool noLayerBreakGuard = false;
    bool allowOversize = false;
    bool reproducibleHeader = false;
    int extraIsoSpace = 0;  // --extra-iso-space, in 64K blocks, on top of the estimate
    string discLabel;
    string metaDir;
    vector<string> positional;
    for (int i = 2; i < argc; ++i)
    {
        const string a = argv[i];
        try
        {
            // The guard sizes had no limit here, while a meta file refuses more than 1024 MB: 2000 built an image
            // with 2000 MB of zeros on this route and was refused on the other. One reading for both now.
            if (a.rfind("--layer-break-guard-before=", 0) == 0 || a.rfind("--layer-break-guard=", 0) == 0)
            {
                const size_t eq = a.find('=');
                int& mb = a.rfind("--layer-break-guard-before=", 0) == 0 ? layerBreakGuardBeforeMB : layerBreakGuardMB;
                if (const std::string err = parseGuardMB(a.substr(0, eq), a.substr(eq + 1), mb); !err.empty())
                {
                    LTRACE(LT_ERROR, 2, err);
                    return ExitCode::Usage;
                }
            }
            else if (a.rfind("--layer-break-lbn=", 0) == 0)
            {
                std::vector<std::string> warnings;
                if (const std::string err = parseLayerBreakList(a.substr(18), layerBreakLbns, warnings); !err.empty())
                {
                    LTRACE(LT_ERROR, 2, "--layer-break-lbn: " << err);
                    return ExitCode::Usage;
                }
                for (const auto& warning : warnings) LTRACE(LT_WARN, 2, "Warning: " << warning);
            }
            else if (a.rfind("--disc-size=", 0) == 0)
            {
                // The disc as a mux takes it: a name, bytes, or sectors with an s. Whole sectors of it are counted.
                const std::string value = a.substr(12);
                const int64_t bytes = MuxerManager::parseDiscSize(value);
                if (bytes < 2048)
                {
                    LTRACE(LT_ERROR, 2,
                           "--disc-size=" << value
                                          << " is not the size of a disc. Use bd25/bd50/bd100/bd128, a byte count "
                                             "with an optional k/m/g/gib suffix (e.g. 25000000000, 24g, 23gib), or "
                                             "the sectors of the disc with an s behind them (e.g. 24438784s).");
                    return ExitCode::Usage;
                }
                discSizeSectors = bytes / 2048;
            }
            else if (a.rfind("--disc-capacity=", 0) == 0)
            {
                // A number of sectors, digits only. It was read up to the first sign that is not a digit, so
                // 24.438.784 was 24 sectors, 66g 66, and 24438784abc was taken; a disc of 24 sectors held nothing.
                const std::string value = a.substr(16);
                if (value.empty() || value.size() > 12 || value.find_first_not_of("0123456789") != std::string::npos ||
                    std::stoll(value) == 0)
                {
                    LTRACE(LT_ERROR, 2,
                           "--disc-capacity=" << value
                                              << " is not a number of sectors. Write it in digits only, such as "
                                                 "24438784 for a 50 GB disc.");
                    return ExitCode::Usage;
                }
                discCapacitySectors = std::stoll(value);
            }
            else if (a == "--original-order")
                originalOrder = true;
            else if (a == "--no-layer-fit")
                layerFit = false;
            else if (a == "--keep-extra-files")
                keepExtras = true;
            else if (a == "--3d-single-copy")
                singleCopy3d = true;
            else if (a == "--inner-only")
                innerOnly = true;
            else if (a == "--no-layer-break-guard")
                noLayerBreakGuard = true;
            else if (a == "--allow-oversize")
                allowOversize = true;
            // The header of the image was always random on this route, so two builds of one folder could not be
            // compared byte for byte, as a direct mux to an ISO can with the same option.
            else if (a == "--constant-iso-hdr")
                reproducibleHeader = true;
            else if (a.rfind("--label=", 0) == 0)
                discLabel = a.substr(8);
            else if (a.rfind("--meta-dir=", 0) == 0)
                metaDir = unquoteStr(a.substr(11));
            // The refusal of an image whose metadata does not fit advises this option, which was not taken here.
            else if (a.rfind("--extra-iso-space=", 0) == 0)
            {
                const string v = a.substr(18);
                if (v.empty() || v.find_first_not_of("0123456789") != string::npos)
                {
                    LTRACE(LT_ERROR, 2, "Invalid value in " << a << ": a number of 64K blocks.");
                    return ExitCode::Usage;
                }
                if (const std::string why =
                        IsoWriter::tooManyExtraBlocks(v.size() > 18 ? INT64_MAX : strtoll(v.c_str(), nullptr, 10));
                    !why.empty())
                {
                    LTRACE(LT_ERROR, 2, why);
                    return ExitCode::Usage;
                }
                extraIsoSpace = static_cast<int>(strToInt32(v.c_str()));
            }
            else if (const std::string unknown = unknownOptionError(a, " for --bdmv-to-iso."); !unknown.empty())
            {
                LTRACE(LT_ERROR, 2, unknown);  // (see unknownOptionError)
                return ExitCode::Usage;
            }
            else
                positional.push_back(a);
        }
        catch (...)
        {
            LTRACE(LT_ERROR, 2, "Invalid value in " << a);
            return ExitCode::Usage;
        }
    }
    if (positional.size() != 2)
    {
        LTRACE(LT_ERROR, 2,
               "Usage: tsMuxeR --bdmv-to-iso [--layer-break-guard=<MB>] [--layer-break-guard-before=<MB>] "
               "[--layer-break-lbn=<sector>] [--disc-size=<size>] [--original-order] [--no-layer-fit] "
               "[--keep-extra-files] [--3d-single-copy] [--inner-only] [--allow-oversize] [--label=<string>] "
               "[--extra-iso-space=<64K blocks>] [--constant-iso-hdr] [--meta-dir=<folder>|none] "
               "<BDMV_folder> <out.iso>");
        return ExitCode::Usage;
    }
    // The older name and the new one say the same thing: one of them is enough, and two that differ are no size
    if (discSizeSectors > 0 && discCapacitySectors > 0 && discSizeSectors != discCapacitySectors)
    {
        LTRACE(LT_ERROR, 2,
               "--disc-size and --disc-capacity both give the size of the disc, and they differ: "
                   << discSizeSectors << " sectors against " << discCapacitySectors << ". Give one of them.");
        return ExitCode::Usage;
    }
    if (discSizeSectors > 0)
        discCapacitySectors = discSizeSectors;
    GuardedIsoOptions opt;
    // ** THE IMAGE HAS AN IMAGE NAME. ** An output without .iso, as "film" for "film.iso", a folder ending in a slash
    // or a name of spaces, was opened as a disc folder, which has no image writer, and the copy ended with a crash
    // (a segmentation fault). It is refused with what to give, as --make-sample asks for a .zip.
    if (!isValidFileName(positional[1]) || !strEndWith(strToLowerCase(positional[1]), ".iso"))
    {
        LTRACE(LT_ERROR, 2,
               "The image is written as an .iso file: name the output <name>.iso, not \"" << positional[1] << "\".");
        return ExitCode::Usage;
    }
    opt.srcRoot = positional[0];
    opt.outIso = positional[1];
    opt.layerBreakGuardMB = layerBreakGuardMB;
    opt.layerBreakGuardBeforeMB = layerBreakGuardBeforeMB;
    opt.layerBreakLbns = layerBreakLbns;
    opt.originalOrder = originalOrder;
    opt.layerFit = layerFit;
    opt.discCapacitySectors = discCapacitySectors;
    opt.keepExtras = keepExtras;
    opt.singleCopy3d = singleCopy3d;
    opt.innerOnly = innerOnly;
    opt.noLayerBreakGuard = noLayerBreakGuard;
    // A guard given by size is written, and the line says the other option is not used.
    if (noLayerBreakGuard && (layerBreakGuardMB >= 0 || layerBreakGuardBeforeMB >= 0))
        LTRACE(LT_WARN, 2,
               "Warning: --no-layer-break-guard and a guard size are both given; the guard of the size given is "
               "used.");
    opt.allowOversize = allowOversize;
    opt.reproducibleHeader = reproducibleHeader;
    opt.extraIsoSpace = extraIsoSpace;
    opt.discLabel = discLabel;
    opt.metaDir = metaDir;
    const std::string image = opt.outIso;  // as given: buildIsoKeepingOld names the file it writes
    const int result = buildIsoKeepingOld(opt);
    // stopped during the copy, or asked to stop while the image was finished and then refused: after Ctrl+C the
    // program ends here as the system ends a stopped one
    if (result != 0 && endBySignal())
        return ExitCode::Stopped;
    if (result == 0)
        noteKeptInnerDisc(image);
    return result;
}

// Without a disc size and without --layer-break-lbn, an image is laid out for the layer break of a BD-R DL: the second
// copy of its file system and any layer break guard go there (BlurayHelper::open). An image larger than that disc is
// burnt to a 66 GB or 100 GB disc, which changes layer elsewhere, and nothing said so. The disc is not chosen from the
// size: an image of 60 GB fits both, and their breaks differ. Breaks given with --layer-break-lbn are the user's, so
// the image is laid out for the disc they belong to.
static void reportBd50Layout(const std::string& image, const char* bd100, const char* bd66)
{
    const auto size = static_cast<int64_t>(getFileSize(image));
    if (size <= BD50_CAPACITY)
        return;
    std::string warning, error;
    const std::vector<int> breaks = defaultLayerBreaks(0, warning, error);
    if (breaks.empty())
        return;
    LTRACE(LT_WARN, 2,
           "Warning: the finished image is "
               << size << " bytes, more than the " << BD50_CAPACITY
               << " bytes of a BD-R DL (50 GB), and it is laid out for the layer break of that disc, at sector "
               << breaks.front()
               << ", as no disc size was given. A disc of 66 GB or 100 GB changes layer elsewhere. Give " << bd100
               << " for a 100 GB disc or " << bd66 << " for a 66 GB one, to lay the image out for it.");
}

static int buildGuardedIso(const GuardedIsoOptions& opt, bool* sizeRefused)
{
    int layerBreakGuardMB = opt.layerBreakGuardMB;
    int layerBreakGuardBeforeMB = opt.layerBreakGuardBeforeMB;
    std::vector<int> layerBreakLbns = opt.layerBreakLbns;
    const bool originalOrder = opt.originalOrder;
    const bool layerFit = opt.layerFit;
    const int64_t discCapacitySectors = opt.discCapacitySectors;
    const bool keepExtras = opt.keepExtras;
    const bool singleCopy3d = opt.singleCopy3d;
    bool innerOnly = opt.innerOnly;
    const bool allowOversize = opt.allowOversize;
    const int extraIsoSpace = opt.extraIsoSpace;
    const string& discLabel = opt.discLabel;
    if (sizeRefused)
        *sizeRefused = false;
    string srcRoot = opt.srcRoot;
    const string outIso = opt.outIso;
    while (!srcRoot.empty() && (srcRoot.back() == '/' || srcRoot.back() == '\\')) srcRoot.pop_back();
    // A common slip is selecting the BDMV folder itself instead of the disc root that contains it.
    // Building from there would put STREAM/ at the ISO root and the disc would not play, so step up
    // to the parent automatically.
    {
        const size_t sep = srcRoot.find_last_of("/\\");
        if (sep != string::npos)
        {
            string base = srcRoot.substr(sep + 1);
            for (auto& c : base) c = static_cast<char>(toupper(c));
            if (base == "BDMV")
            {
                srcRoot = srcRoot.substr(0, sep);
                LTRACE(LT_INFO, 2, "The selected folder is BDMV itself; using its parent " << srcRoot);
            }
        }
    }
    // A disc image as the source is read where it is; written over by the new image, it would be gone. The output as
    // given: over an image that is there, outIso is its temporary name (buildIsoKeepingOld).
    if (std::string image; discImage::split(srcRoot, &image, nullptr))
    {
        std::error_code ec;
        if (std::filesystem::equivalent(fsPath(image), fsPath(shownOutputName(outIso)), ec) && !ec)
        {
            LTRACE(LT_ERROR, 2,
                   "The output " << shownOutputName(outIso)
                                 << " is the disc image the folder is read from, and writing it would "
                                 << "destroy that source. Choose another output name.");
            return ExitCode::Usage;
        }
    }

    // normalize a full source path to a forward-slash, disc-relative path (strip srcRoot prefix, unify
    // separators, collapse the '//' that findFiles() leaves where the recursion concatenates paths)
    // --meta-dir: each file of the folder given, and its place on the disc
    std::map<string, string> metaRel;
    auto toRel = [&srcRoot, &metaRel](const string& full)
    {
        if (const auto it = metaRel.find(full); it != metaRel.end())
            return it->second;
        string out;
        for (char c : full.substr(srcRoot.size()))
        {
            if (c == '\\')
                c = '/';
            if (c == '/' && (out.empty() || out.back() == '/'))
                continue;
            out += c;
        }
        return out;
    };

    vector<string> files;
    // findDirs() appends "*" to the path, so the walk root needs a trailing separator to list children
    if (!findFilesRecursive(srcRoot + getDirSeparator(), "*", &files) || files.empty())
    {
        LTRACE(LT_ERROR, 2, "No files found under " << srcRoot);
        return ExitCode::Source;
    }
    // --meta-dir: the disc's title and pictures from a folder of one's own, in place of the folder's BDMV/META/DL
    if (!opt.metaDir.empty())
    {
        const size_t before = files.size();
        files.erase(std::remove_if(files.begin(), files.end(), [&toRel](const string& f)
                                   { return strToUpperCase(toRel(f)).rfind("BDMV/META/DL/", 0) == 0; }),
                    files.end());
        const size_t replaced = before - files.size();
        if (strToLowerCase(opt.metaDir) == "none")
            LTRACE(
                LT_INFO, 2,
                "--meta-dir=none: the image gets no title and no pictures (BDMV/META/DL)"
                    << (replaced ? ", and its own " + std::to_string(replaced) + " files there are left out." : "."));
        else
        {
            const DiscMeta meta = readGivenDiscMeta(opt.metaDir);
            LTRACE(
                LT_INFO, 2,
                "The disc's title and pictures, from --meta-dir: "
                    << describeDiscMeta(meta)
                    << (replaced ? ", in place of the folder's own " + std::to_string(replaced) + " files there" : ""));
            for (const auto& name : meta.files)
            {
                const string full = meta.folder + getDirSeparator() + name;
                metaRel[full] = "BDMV/META/DL/" + name;
                files.push_back(full);
            }
        }
    }
    // The order of the listing decides the order of the entries and their unique ids in the image, and a folder lists
    // its names in no fixed order on Linux and macOS (on Windows too, off NTFS). One order on every system, the one an
    // NTFS folder gives: the files of a folder before its subfolders, each by name with the letters a-z taken as A-Z,
    // then byte for byte, so the same folder gives the same image everywhere.
    {
        auto lessName = [](const string& a, const string& b)
        {
            auto up = [](unsigned char c) { return c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c; };
            const size_t n = (std::min)(a.size(), b.size());
            for (size_t i = 0; i < n; ++i)
                if (up(a[i]) != up(b[i]))
                    return up(a[i]) < up(b[i]);
            return a.size() != b.size() ? a.size() < b.size() : a < b;
        };
        auto lessPath = [&lessName](const string& a, const string& b)
        {
            size_t pa = 0, pb = 0;
            for (;;)
            {
                const size_t ea = a.find('/', pa), eb = b.find('/', pb);
                const string na = a.substr(pa, ea == string::npos ? string::npos : ea - pa);
                const string nb = b.substr(pb, eb == string::npos ? string::npos : eb - pb);
                if (na != nb)
                {
                    // a file of this folder comes before a subfolder of it
                    if ((ea == string::npos) != (eb == string::npos))
                        return ea == string::npos;
                    return lessName(na, nb);
                }
                if (ea == string::npos || eb == string::npos)
                    return ea == string::npos && eb != string::npos;
                pa = ea + 1;
                pb = eb + 1;
            }
        };
        vector<std::pair<string, string>> listed;
        listed.reserve(files.size());
        for (auto& f : files) listed.emplace_back(toRel(f), std::move(f));
        std::sort(listed.begin(), listed.end(),
                  [&lessPath](const std::pair<string, string>& a, const std::pair<string, string>& b)
                  { return lessPath(a.first, b.first); });
        for (size_t i = 0; i < listed.size(); ++i) files[i] = std::move(listed[i].second);
    }

    // keep BD structure only (drop MakeMKV/other helper folders); precompute disc-relative paths + sizes
    struct Item
    {
        string full;
        string rel;
        int64_t size;
        int ssifGroup;  // -1 for an ordinary file; otherwise the 3D group this one entry stands for
    };
    vector<Item> items;
    int64_t total = 0;
    // Only the disc-structure folders belong in a BD-ROM image. A whitelist keeps everything else
    // out by construction: previously built ISOs sitting next to BDMV, MakeMKV helper folders,
    // desktop.ini and other strays would otherwise be muxed in (and inflate the size until the
    // image no longer fits the disc).
    std::set<string> skippedTop;
    for (auto& f : files)
    {
        const string rel = toRel(f);
        string top = rel.substr(0, rel.find('/'));
        for (auto& c : top) c = static_cast<char>(toupper(c));
        // --keep-extra-files opts out of the whitelist so companion files (readme, cover art, extra
        // folders) are written to the disc image alongside the BD structure.
        if (!keepExtras && top != "BDMV" && top != "CERTIFICATE" && top != "AACS")
        {
            if (!top.empty())
                skippedTop.insert(rel.substr(0, rel.find('/')));
            continue;
        }
        const auto sz = static_cast<int64_t>(getFileSize(f));
        items.push_back({f, rel, sz, -1});
        total += sz;
    }
    for (const auto& s : skippedTop)
        LTRACE(LT_INFO, 2, "  skipping \"" << s << "\" (not part of the BDMV disc structure)");

    // ** A FOLDER OF STILL ENCRYPTED CLIPS IS REFUSED. ** Its .m2ts and .ssif files were copied into the image byte for
    // byte without a word, while a mux refuses the same clips, and an image of them does not play. Each stream file
    // of the image is tested as a mux tests a clip (encryptedInput.h), and the folder is refused before the image is
    // opened. Nothing is decrypted. The folder a mux with --inner-only has just made is its own output and is not
    // tested.
    if (!opt.partOfMux)
    {
        size_t streamFiles = 0;
        size_t encrypted = 0;
        for (const auto& item : items)
        {
            const string ext = strToUpperCase(extractFileExt(item.rel));
            if (ext != "M2TS" && ext != "SSIF")
                continue;
            ++streamFiles;
            if (isEncryptedInput(item.full, true))
                ++encrypted;
        }
        if (encrypted > 0)
            THROW(ERR_SOURCE, "bdmv-to-iso: " << encrypted << " of the " << streamFiles
                                              << " stream files (.m2ts, .ssif) of " << srcRoot
                                              << " cannot be read. Nothing was written.")
    }

    // Two names of one folder that a UDF file identifier cannot tell apart: a name in 16 bit characters keeps only
    // its first 127. The writer refused them only when it finished the image, so a refused image was left behind,
    // 43 MB in the case measured. Every level of every path is checked here, before the image is opened.
    //
    // Compared as the text the identifiers hold, not as their bytes: a name of 127 Latin letters is kept in 8 bit
    // characters, and the same 127 letters with one more character outside Latin-1 are kept in 16 bit ones, cut to the
    // same 127. The bytes differed, and both were written as two entries a reader shows with one name.
    {
        const auto textOf = [](const std::vector<uint8_t>& id)
        {
            std::u16string text;
            if (!id.empty() && id[0] == 16)
                for (size_t i = 1; i + 1 < id.size(); i += 2)
                    text.push_back(static_cast<char16_t>(id[i] << 8 | id[i + 1]));
            else
                for (size_t i = 1; i < id.size(); ++i) text.push_back(id[i]);
            return text;
        };
        std::map<std::pair<string, std::u16string>, string> seen;
        for (const auto& item : items)
        {
            string parent;
            size_t from = 0;
            while (from <= item.rel.size())
            {
                const size_t slash = item.rel.find('/', from);
                const string part = item.rel.substr(from, slash == string::npos ? string::npos : slash - from);
                const auto [it, isNew] = seen.emplace(std::make_pair(parent, textOf(udfFileIdentifier(part))), part);
                if (!isNew && it->second != part)
                    THROW(ERR_SOURCE, "bdmv-to-iso: the names \""
                                          << it->second << "\" and \"" << part << "\" in "
                                          << (parent.empty() ? string("the disc folder") : parent)
                                          << " are the same as far as a UDF file identifier holds a name. "
                                             "Shorten one of them.")
                if (slash == string::npos)
                    break;
                parent += part + "/";
                from = slash + 1;
            }
        }
    }

    // A 3D disc stores its video ONCE and names it three times: the .ssif and the two .m2ts are
    // views over the same sectors. Copying all three by name writes the video twice and roughly
    // doubles the image. --3d-single-copy writes it once instead, the way the disc itself does.
    const std::vector<BdSsifGroup> ssifGroups = bdFindSsifGroups(srcRoot);
    size_t interleavedGroups = 0;
    size_t missingSsif = 0;
    for (const auto& g : ssifGroups)
    {
        // A folder copied without its .ssif files used to give an image that played in 2D without a word.
        // The .ssif holds no data of its own, so --3d-single-copy rebuilds it from the two clips.
        if (g.ssifMissing)
        {
            ++missingSsif;
            LTRACE(LT_INFO, 2,
                   "  3D: " << g.ssifRel << " is missing from the folder; it "
                            << (singleCopy3d ? "is rebuilt" : "can be rebuilt") << " from " << g.baseRel << " and "
                            << g.depRel);
            continue;
        }
        int64_t dup = 0;
        for (const int64_t c : g.baseChunkBytes) dup += c;
        for (const int64_t c : g.depChunkBytes) dup += c;
        LTRACE(LT_INFO, 2,
               "  3D: " << g.ssifRel << " is " << g.baseRel << " and " << g.depRel << " interleaved in "
                        << g.baseChunkBytes.size() << " chunk pairs, so " << dup / (1024 * 1024)
                        << " MB of this image is the same video twice");
    }
    if (ssifGroups.size() > missingSsif && !singleCopy3d)
        LTRACE(LT_INFO, 2, "  3D: add --3d-single-copy to store that video once, as the source disc does");
    if (missingSsif > 0 && !singleCopy3d)
        LTRACE(LT_WARN, 2,
               "Warning: " << missingSsif
                           << " of the 3D files (.ssif) are missing from the folder, so this image plays those titles "
                              "in 2D only. Add --3d-single-copy to rebuild them from their two views, as the disc "
                              "stores them.");

    // Fold each group's three files into ONE entry in the copy list, sized at what the group really
    // costs the image: both views, once. Everything downstream then works off the truth, so the
    // largest-first sort still puts the main feature at the front, the capacity check still refuses
    // an image that will not fit, and the progress bar still ends at 100.
    if (singleCopy3d && !ssifGroups.empty())
    {
        auto upperOf = [](string t)
        {
            for (auto& c : t) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
            return t;
        };
        std::map<string, size_t> memberOf;  // three entries per group, all pointing at it
        for (size_t gi = 0; gi < ssifGroups.size(); ++gi)
        {
            memberOf[upperOf(ssifGroups[gi].ssifRel)] = gi;
            memberOf[upperOf(ssifGroups[gi].baseRel)] = gi;
            memberOf[upperOf(ssifGroups[gi].depRel)] = gi;
        }
        vector<Item> kept;
        kept.reserve(items.size());
        vector<bool> placed(ssifGroups.size(), false);
        int64_t saved = 0;
        for (const auto& it : items)
        {
            const auto found = memberOf.find(upperOf(it.rel));
            if (found == memberOf.end())
            {
                kept.push_back(it);
                continue;
            }
            const size_t gi = found->second;
            if (placed[gi])
                continue;  // the group is already in the list; its other two names add nothing
            placed[gi] = true;
            int64_t payload = 0;
            for (const int64_t c : ssifGroups[gi].baseChunkBytes) payload += c;
            for (const int64_t c : ssifGroups[gi].depChunkBytes) payload += c;
            kept.push_back({string(), ssifGroups[gi].ssifRel, payload, static_cast<int>(gi)});
            if (!ssifGroups[gi].ssifMissing)
                saved += payload;  // exactly the second copy that is no longer written (none when it was missing)
            ++interleavedGroups;
        }
        items.swap(kept);
        total = 0;
        for (const auto& it : items) total += it.size;
        if (interleavedGroups > 0 && saved > 0)  // nothing is saved for a .ssif the folder did not have
            LTRACE(LT_INFO, 2,
                   "  3D: writing " << interleavedGroups << " interleaved group(s) once, so the image is "
                                    << saved / (1024 * 1024) << " MB smaller");
    }
    if (items.empty())
    {
        LTRACE(LT_ERROR, 2, "No BDMV content found under " << srcRoot);
        return ExitCode::Source;
    }

    // Match tsMuxeR's own BD authoring: give the ISO the full standard folder structure by default so
    // players that expect it are satisfied. The empty standard folders (META/BDJO/JAR/AUXDATA + the
    // CERTIFICATE/BACKUP sub-tree) are added after the copy via BlurayHelper::createBluRayDirs(); here we
    // populate BACKUP with the small navigation files (never the large .m2ts, which BACKUP excludes) when
    // the source disc did not ship its own BACKUP.
    auto up = [](string s)
    {
        for (auto& c : s) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
        return s;
    };
    auto has = [&](const char* prefix)
    {
        const string p = up(prefix);
        for (const auto& it : items)
            if (up(it.rel).rfind(p, 0) == 0)
                return true;
        return false;
    };
    const bool hasBdmv = has("BDMV/");
    if (hasBdmv && !has("BDMV/BACKUP/"))
    {
        auto baseName = [](const string& r)
        {
            const auto p = r.find_last_of('/');
            return p == string::npos ? r : r.substr(p + 1);
        };
        vector<Item> backup;
        for (const auto& it : items)
        {
            const string R = up(it.rel);
            string dst;
            if (R == "BDMV/INDEX.BDMV")
                dst = "BDMV/BACKUP/index.bdmv";
            else if (R == "BDMV/MOVIEOBJECT.BDMV")
                dst = "BDMV/BACKUP/MovieObject.bdmv";
            else if (R.rfind("BDMV/PLAYLIST/", 0) == 0)
                dst = "BDMV/BACKUP/PLAYLIST/" + baseName(it.rel);
            else if (R.rfind("BDMV/CLIPINF/", 0) == 0)
                dst = "BDMV/BACKUP/CLIPINF/" + baseName(it.rel);
            else if (R.rfind("BDMV/BDJO/", 0) == 0)
                dst = "BDMV/BACKUP/BDJO/" + baseName(it.rel);
            if (!dst.empty())
                backup.push_back({it.full, dst, it.size, -1});
        }
        for (const auto& b : backup)
        {
            items.push_back(b);
            total += b.size;
        }
        if (!backup.empty())
            LTRACE(LT_INFO, 2, "  standard folders: generated BACKUP from " << backup.size() << " navigation file(s)");
    }

    // A stream file, and the first view of a 3D group, starts on a 64 KB boundary of the image: up to 31 sectors of
    // zeros before each, which the arithmetic below keeps room for
    auto isStreamItem = [](const Item& it)
    {
        const string r = strToUpperCase(it.rel);
        return it.ssifGroup >= 0 || strEndWith(r, ".M2TS") || strEndWith(r, ".SSIF");
    };
    // The navigation files (every file under BDMV but the streams, and CERTIFICATE) come first, at the start of layer
    // 0, where a player reads them before any stream; they keep the order of the listing. BACKUP is written behind all
    // the data by IsoWriter in any case. Then the streams and any other file: by default the largest first, so the main
    // movie straddles the layer break and gets the guard band; --original-order keeps them in the order of the listing,
    // better for seamless branching titles whose many segments should stay physically close to their playback order.
    auto isNavigationItem = [&isStreamItem](const Item& it)
    {
        if (isStreamItem(it))
            return false;
        const string r = strToUpperCase(it.rel);
        return (r.rfind("BDMV/", 0) == 0 && r.rfind("BDMV/BACKUP/", 0) != 0) || r.rfind("CERTIFICATE/", 0) == 0;
    };
    const auto afterNavigation = std::stable_partition(items.begin(), items.end(), isNavigationItem);
    if (!originalOrder)
        std::stable_sort(afterNavigation, items.end(), [](const Item& a, const Item& b) { return a.size > b.size; });

    const int64_t alignSectors = 31 * static_cast<int64_t>(std::count_if(items.begin(), items.end(), isStreamItem));

    // The copy buffer below, named here because two pieces of arithmetic depend on its size: a guard
    // pad is laid down from wherever the current write lands to the far edge of the zone, so it can
    // begin up to one whole buffer before the zone starts and the image grows by that much more than
    // the guard asked for.
    constexpr int64_t COPY_BUFFER_BYTES = 16 * 1024 * 1024;
    const int64_t overrunSectors = COPY_BUFFER_BYTES / 2048;

    // --inner-only: keep the payload on the inner tracks of every layer and pad each layer's outer edge
    // (the rim) with zeros. BD-R DL fixes the layer break at the physical layer-0 capacity, so the drive
    // cannot be made to jump early; instead we widen the layer-break guard symmetrically, which pushes the
    // movie toward both hubs and fills the outer/rim part with zeros. The worst-burned outer tracks then
    // carry no data. Needs the disc capacity to know the free space.
    // --layer-break-guard-before on its own is a guard before the break only; it was ignored. Without breaks given, the
    // breaks are those of the disc --disc-capacity names (its sectors split over its layers), or the break of a
    // BD-R DL: a 100 GB disc got the guard at half a BD50.
    if (layerBreakGuardMB < 0 && layerBreakGuardBeforeMB >= 0)
        layerBreakGuardMB = 0;
    if ((layerBreakGuardMB >= 0 || innerOnly) && layerBreakLbns.empty())
    {
        std::string warning, error;
        layerBreakLbns = defaultLayerBreaks(discCapacitySectors > 0 ? discCapacitySectors * 2048 : 0, warning, error);
        if (!error.empty())
        {
            LTRACE(LT_ERROR, 2, error);
            return ExitCode::Usage;
        }
        if (!warning.empty())
            LTRACE(LT_WARN, 2, warning);
        if (layerBreakLbns.empty())
        {
            // --inner-only alone asks for no guard, and says below why it has nothing to do
            if (layerBreakGuardMB >= 0)
                LTRACE(LT_WARN, 2, "Warning: a single layer disc has no layer break, so the guard is not applied.");
            layerBreakGuardMB = -1;
            layerBreakGuardBeforeMB = -1;
        }
    }
    // The zone of each break --inner-only pads, in sectors, for IsoWriter::setLayerBreakGuards. Empty when it pads
    // none.
    std::vector<int> innerBefore, innerAfter;
    int innerLayers = 0;  // the layers of the disc --inner-only lays out, 0 when it lays out none
    if (innerOnly)
    {
        if (discCapacitySectors <= 0)
        {
            LTRACE(LT_ERROR, 2,
                   "--inner-only needs the disc capacity; add --disc-size, such as --disc-size=bd50, or the Free "
                   "Sectors of your disc with an s behind them (--disc-size=24438784s)");
            return ExitCode::Usage;
        }
        // A disc of one layer has no layer change and no outer edge before one: its data starts at the centre and
        // ends where it ends. A break was made up at half the disc and padded, which put the second half of the data
        // at the rim, the very place the option keeps empty.
        if (layerBreakLbns.empty())
        {
            LTRACE(LT_INFO, 2,
                   "  inner-only: a single layer disc has no layer break and no outer edge to pad: its data already "
                   "starts at the centre of the disc. The image is laid out as without --inner-only.");
            innerOnly = false;
        }
    }
    if (innerOnly)
    {
        // Blu-ray discs of more than one layer use the opposite track path: layer 0 is written from the centre (the
        // hub) out to the rim, layer 1 from the rim back to the hub, layer 2 from the hub out again, layer 3 back in.
        // So the first and third layer changes are at the RIM and the second is at the HUB. Each layer keeps an even
        // share of the data at its hub end, and only the rim breaks are padded, each from the end of its outward layer
        // to the start of the data of its inward one. The hub break gets no zeros: the data runs across it from one
        // layer's hub end to the next one's. With an odd number of layers the image ends inside the last layer, from
        // the hub outward, and the rest of that layer is left unwritten. Every break used to get the same zone around
        // it, which padded the hub of a 100 GB or 128 GB disc and moved the data of layer 2 to its rim.
        //
        // A pair of layers around a rim break holds two shares. The last pair, which ends at the end of the disc,
        // also keeps the margin and every pad's overrun, as the one pair of a two-layer disc always has, so a
        // two-layer image comes out as before. The overrun: a pad starts wherever the current write lands, up to one
        // copy buffer before its zone.
        const int64_t payloadSectors = (total + 2047) / 2048;
        const int64_t marginSectors = 8192 + alignSectors;  // ~16 MB for UDF overhead + a small inner free tail
        const int nLayers = static_cast<int>(layerBreakLbns.size()) + 1;
        std::vector<int64_t> bound(1, 0);  // where each layer starts, and the end of the disc
        for (const int b : layerBreakLbns) bound.push_back(b);
        bound.push_back(discCapacitySectors);
        std::vector<int64_t> share(nLayers, payloadSectors / nLayers);
        share.back() = payloadSectors - payloadSectors / nLayers * (nLayers - 1);
        const int nPads = nLayers / 2;
        std::vector<int> rimBreaks;
        std::vector<int64_t> guard;
        for (int j = 1; j < nLayers; j += 2)
        {
            const bool lastPair = j + 1 == nLayers;
            const int64_t reserve = lastPair ? marginSectors + nPads * overrunSectors : 0;
            rimBreaks.push_back(layerBreakLbns[j - 1]);
            guard.push_back((bound[j + 1] - bound[j - 1] - share[j - 1] - share[j] - reserve) / 2);
        }
        // With an odd count, the last layer holds its share plus all the margin and overruns: when the disc is near
        // full the zones give way, the last one first, so the image still ends inside the disc.
        int64_t excess = payloadSectors + marginSectors + nPads * overrunSectors - discCapacitySectors;
        for (const int64_t g : guard) excess += 2 * g;
        for (size_t k = guard.size(); excess > 0 && k-- > 0;)
        {
            const int64_t take = (std::min)((excess + 1) / 2, (std::max<int64_t>)(guard[k], 0));
            guard[k] -= take;
            excess -= 2 * take;
        }
        bool room = true;
        for (const int64_t g : guard)
            if (g <= 0)
                room = false;
        // "Keeping the normal guard" was said whatever was given. Only a guard asked for with --layer-break-guard
        // (taken by --bdmv-to-iso beside --inner-only) is kept here; without one there is no guard to keep, and a
        // direct mux never has one, since a meta line refuses the two together. Measured: a 355 MB image on the direct
        // route said it kept the guard and was written with no zeros at the break.
        if (!room && layerBreakGuardMB >= 0)
            LTRACE(LT_WARN, 2,
                   "--inner-only: the disc is (nearly) full, so there is no room to pad; the guard given by "
                   "--layer-break-guard is used instead");
        else if (!room)
            LTRACE(LT_WARN, 2,
                   "--inner-only: the disc is (nearly) full, so there is no room to pad; the image is laid out with "
                   "no zeros at the layer break");
        else
        {
            // whole MB, as the guard has always been given
            std::vector<int> guardMB;
            for (const int64_t g : guard) guardMB.push_back(static_cast<int>(g * 2048 / (1024 * 1024)));
            // With --bdmv-to-iso a guard is taken beside --inner-only, as it was when released, with a warning.
            // The guard was replaced without a word. A meta line refuses the two together, so this is that
            // route only.
            if (layerBreakGuardMB >= 0)
                LTRACE(LT_WARN, 2,
                       "Warning: --inner-only works out the zeros at the layer break from the disc and the data, so "
                       "the guard given by --layer-break-guard or --layer-break-guard-before is not used.");
            layerBreakGuardMB = guardMB.front();
            layerBreakGuardBeforeMB = guardMB.front();
            if (nLayers == 2)
                LTRACE(LT_INFO, 2,
                       "  inner-only: data on the inner tracks; guard " << guardMB.front()
                                                                        << " MB each side over 1 break(s), "
                                                                           "outer/rim padded with zeros");
            else
            {
                LTRACE(LT_INFO, 2,
                       "  inner-only: data on the inner tracks of each of the "
                           << nLayers << " layers, about " << share.front() / 512
                           << " MB each; zeros only where a layer ends at the outer edge");
                for (int j = 1; j < nLayers; ++j)
                {
                    if (j % 2 == 1)
                        LTRACE(LT_INFO, 2,
                               "    break " << j << " at sector " << layerBreakLbns[j - 1]
                                            << " (outer edge): " << guardMB[j / 2] << " MB of zeros each side");
                    else
                        LTRACE(LT_INFO, 2,
                               "    break " << j << " at sector " << layerBreakLbns[j - 1]
                                            << " (centre of the disc): no zeros, the data runs on into layer " << j);
                }
                if (nLayers % 2 == 1)
                    LTRACE(LT_INFO, 2,
                           "    the image ends inside layer " << nLayers - 1
                                                              << ", which is written from the centre outward; the rest "
                                                                 "of it is left unwritten");
            }
            // Only the rim breaks are given to the writer, each with its own zone
            layerBreakLbns = rimBreaks;
            innerLayers = nLayers;
            for (const int mb : guardMB)
            {
                const int sectors = static_cast<int>(static_cast<int64_t>(mb) * 1024 * 1024 / 2048);
                innerBefore.push_back(sectors);
                innerAfter.push_back(sectors);
            }
        }
    }

    // the metadata partition must hold ~1 File Entry per file + directory content; size it from the count
    // Each folded 3D group is one entry in `items` but still three files in the image.
    // A folder takes two sectors, its entry and its contents, and a file one: a tree of some 300 folders of one file
    // each was refused, its metadata did not fit, as only the files were counted.
    std::set<string> folders;
    for (const auto& it : items)
        for (size_t s = it.rel.find_first_of("/\\"); s != string::npos; s = it.rel.find_first_of("/\\", s + 1))
            folders.insert(strToUpperCase(it.rel.substr(0, s)));
    int baseISOBlocks = static_cast<int>(items.size() + 2 * folders.size() + 2 * interleavedGroups) / 32 + 16;
    // The estimate gives each folder one sector for its listing. A listing holds 38 bytes and the name for each
    // entry, so a folder of many files, or of files with long names, needs many more: 6000 names of 230 characters
    // in one folder need about 800 sectors, the image was refused at the very end, after every byte had been
    // copied, and only --extra-iso-space helped. The listings are counted from the names now, and the area is
    // enlarged where the estimate would not hold them; an image the estimate fits is left exactly as it was.
    {
        std::map<string, int64_t> listingBytes;  // folder ("" = the root) -> size of its listing
        std::set<string> listedFolders;
        auto addPath = [&](const string& rel)
        {
            string parent;
            size_t from = 0;
            while (from <= rel.size())
            {
                const size_t slash = rel.find('/', from);
                const string part = rel.substr(from, slash == string::npos ? string::npos : slash - from);
                const bool isFolder = slash != string::npos;
                if (!isFolder || listedFolders.insert(parent + part).second)
                    listingBytes[parent] += (38 + static_cast<int64_t>(udfFileIdentifier(part).size()) + 3) / 4 * 4;
                if (!isFolder)
                    break;
                parent += part + "/";
                from = slash + 1;
            }
        };
        for (const auto& it : items)
        {
            if (it.ssifGroup >= 0 && static_cast<size_t>(it.ssifGroup) < ssifGroups.size())
            {
                const BdSsifGroup& g = ssifGroups[static_cast<size_t>(it.ssifGroup)];
                for (const string* rel : {&g.ssifRel, &g.baseRel, &g.depRel}) addPath(*rel);
            }
            else
                addPath(it.rel);
        }
        listingBytes[""];  // the root has a listing even when it holds no file
        int64_t sectors = static_cast<int64_t>(items.size() + 2 * interleavedGroups);  // one File Entry per file
        for (const auto& [folder, bytes] : listingBytes)
            sectors += 1 + (40 + bytes + 2047) / 2048;  // its File Entry, and the listing behind its parent entry
        // The file set and terminating descriptors, the system stream folder, and room for the standard folders
        // createBluRayDirs adds
        sectors += 16 + 64;
        const int neededBlocks = static_cast<int>((sectors + 31) / 32);
        if (neededBlocks > baseISOBlocks)
            baseISOBlocks = neededBlocks;
    }
    const int extraISOBlocks = baseISOBlocks + extraIsoSpace;

    // An image whose data crosses a layer break gets a guard of 288 MB after each break and 18 MB before it when none
    // is given, as a burnt dual-layer disc often reads badly at the layer change and a player then stalls there. The
    // breaks are found as for a guard given. --inner-only lays out zeros of its own, and an image that ends before the
    // break is left as it was. An image that would not fit the disc with the guard is written without it, with a
    // warning: only a guard asked for may refuse the build below.
    bool defaultGuard = false;
    if (!opt.noLayerBreakGuard && !opt.innerOnly && layerBreakGuardMB < 0 && layerBreakGuardBeforeMB < 0)
    {
        std::string warning, error;
        const std::vector<int> breaks =
            !layerBreakLbns.empty()
                ? layerBreakLbns
                : defaultLayerBreaks(discCapacitySectors > 0 ? discCapacitySectors * 2048 : 0, warning, error);
        // the before-zone of IsoWriter::setLayerBreakGuard(afterSectors): a sixteenth, at least 4 MB
        constexpr int64_t afterSectors = static_cast<int64_t>(DEFAULT_GUARD_AFTER_MB) * 1024 * 1024 / 2048;
        constexpr int64_t beforeSectors =
            (std::min)(afterSectors, (std::max<int64_t>)(4 * 1024 * 1024 / 2048, afterSectors / 16));
        constexpr int64_t udfSectors = 8192;  // the UDF reserve of the capacity check below
        const int64_t dataSectors = (total + 2047) / 2048 + alignSectors + udfSectors;
        if (error.empty() && !breaks.empty() && dataSectors > static_cast<int64_t>(breaks.front()) - beforeSectors)
        {
            // Without a disc, the one the breaks belong to: the layers hold the data evenly, so the disc ends one
            // layer past the last break.
            const int64_t capacity =
                discCapacitySectors > 0 ? discCapacitySectors : static_cast<int64_t>(breaks.back()) + breaks.front();
            int64_t guardSectors = 0;
            for (const int bp : breaks)
                if (dataSectors > static_cast<int64_t>(bp) - beforeSectors)
                    guardSectors += beforeSectors + afterSectors + overrunSectors;
            if (dataSectors + guardSectors > capacity)
                LTRACE(LT_WARN, 2,
                       "Warning: the image does not fit the disc with the layer break guard, so it is written without "
                       "it. A burnt dual-layer disc may then read badly at the layer change.");
            else
            {
                defaultGuard = true;
                layerBreakLbns = breaks;
                layerBreakGuardMB = DEFAULT_GUARD_AFTER_MB;
            }
        }
    }

    LTRACE(
        LT_INFO, 2,
        "bdmv-to-iso: " << items.size() << " files, " << static_cast<int64_t>(total / 1000000) << " MB -> " << outIso);
    if (layerBreakGuardMB >= 0 && !defaultGuard)
    {
        // the size of the first file after the navigation files is only meaningful for largest-first (it names the
        // main movie); in original order it is any clip
        if (originalOrder)
            LTRACE(LT_INFO, 2,
                   "  layer-break guard " << layerBreakGuardMB << " MB after"
                                          << (layerBreakGuardBeforeMB >= 0 ? " + custom before-zone" : "")
                                          << "; original file order");
        else
        {
            const auto firstAfterNavigation = std::find_if_not(items.begin(), items.end(), isNavigationItem);
            const int64_t firstMB =
                firstAfterNavigation == items.end() ? 0 : static_cast<int64_t>(firstAfterNavigation->size / 1000000);
            LTRACE(LT_INFO, 2,
                   "  layer-break guard " << layerBreakGuardMB << " MB after"
                                          << (layerBreakGuardBeforeMB >= 0 ? " + custom before-zone" : "")
                                          << "; largest file first (" << firstMB << " MB)");
        }
    }

    // Fit-to-disc check. Of the three padding paths only --inner-only ever consulted the target
    // capacity: it sizes its guard FROM the free space. A manual --layer-break-guard added its
    // padding with no reference to the capacity, and a plain build wrote the image with no
    // reference to it either. Measured on this tree: a folder left 2 MB under a BD50 produced an
    // image 2.06 MB OVER it, and a 288 MB guard on a full BD50 produced one 329 MB over. Both were
    // silent and both exited 0, so the first sign of trouble was a failed burn.
    //
    // Four things make up the finished image. Two are CERTAIN before a byte is written:
    //   payload  the source files, each rounded up to whole sectors
    //   guard    both zones of every break the payload actually reaches. The before-zone is a
    //            sixteenth of the after-zone with a 4 MB floor, unless --layer-break-guard-before
    //            sets it outright. A zone beyond the end of the payload is never padded at all
    // and two are only BOUNDED:
    //   overrun  checkLayerBreakPoint() pads from wherever the current write lands to the far edge
    //            of the zone, so a guarded break costs anywhere from nothing to one whole copy
    //            buffer MORE than the guard asked for. Measured 5.94 MB on a BD50 and 15.06 MB on
    //            a 1 GB payload: real, variable, and not knowable in advance
    //   UDF      the volume structures, which grow with the disc because the metadata partition
    //            takes another 64 KB block per 16 GB: 3.81 MB on a BD25, 4.06 on a BD50, 4.44 on
    //            a BD100
    //
    // That difference decides what may be refused. Payload plus guard zones is a true lower bound:
    // the pad always covers at least the whole zone, so nothing can bring the image below it and
    // exceeding the capacity there is a fact rather than a forecast. Refusing on it turns away no
    // correct build. The bounded two may not refuse anything, so a build that clears the lower
    // bound but lands inside them is reported as close rather than judged, and the finished image
    // is measured exactly further down, where no model is needed.
    //
    // Refusing up front costs a second, where finding out afterwards costs an hour of copying.
    constexpr int64_t UDF_MARGIN_SECTORS = 8192;  // ~16 MB, the same reserve --inner-only uses
    const int64_t payloadSect = (total + 2047) / 2048;
    int64_t guardZoneSectors = 0;     // certain: the pad is never smaller than this
    int64_t guardOverrunSectors = 0;  // bounded: 0 to one copy buffer for each break reached
    if (layerBreakGuardMB >= 0)
    {
        const int64_t afterSectors = static_cast<int64_t>(layerBreakGuardMB) * 1024 * 1024 / 2048;
        int64_t beforeSectors = static_cast<int64_t>(layerBreakGuardBeforeMB) * 1024 * 1024 / 2048;
        if (layerBreakGuardBeforeMB < 0)
        {
            // mirrors IsoWriter::setLayerBreakGuard(afterSectors): a sixteenth, with a 4 MB floor,
            // never larger than the after-zone itself
            constexpr int64_t floorSectors = 4 * 1024 * 1024 / 2048;
            beforeSectors = afterSectors / 16 < floorSectors ? floorSectors : afterSectors / 16;
            if (beforeSectors > afterSectors)
                beforeSectors = afterSectors;
        }
        const std::vector<int>& breaks = layerBreakLbns;  // filled above, as BlurayHelper fills them
        for (const int bp : breaks)
        {
            // A zone the payload never reaches costs nothing, so counting it would refuse builds
            // that fit. The payload alone reaching the zone is the conservative test: the header
            // and any earlier pad only push the data further in, never back.
            if (payloadSect > static_cast<int64_t>(bp) - beforeSectors)
            {
                guardZoneSectors += beforeSectors + afterSectors;
                guardOverrunSectors += overrunSectors;
            }
        }
    }
    // over an image that is there, written under a temporary name (buildIsoKeepingOld): the room for both images, by
    // the size of this one with the room for its file system; a mux has said it by its own estimate
    if (opt.tempName && !opt.partOfMux)
    {
        const std::filesystem::path image = fsPath(outIso);
        warnRoomForBoth(image.has_parent_path() ? image.parent_path() : std::filesystem::path("."),
                        (payloadSect + guardZoneSectors + UDF_MARGIN_SECTORS) * 2048);
    }
    // --inner-only is exempt from the ESTIMATE only. It has already done this arithmetic against the
    // same capacity, reserving both the UDF margin and the overrun, so its guard is by construction
    // whatever is left over; estimating it again would count those reserves twice and refuse every
    // inner-only build. The exact check below still applies, and matters most there, since that path
    // fills the disc deliberately.
    if (discCapacitySectors <= 0)
        LTRACE(LT_INFO, 2, "  no --disc-size given, so the image is NOT checked against a disc size");
    else if (innerOnly)
        LTRACE(LT_INFO, 2, "  capacity: --inner-only sized the guard from the disc; the image is checked when written");
    else
    {
        const int64_t leastSectors = payloadSect + guardZoneSectors;  // the image cannot come out smaller
        const double capMB = static_cast<double>(discCapacitySectors) / 512.0;
        if (leastSectors > discCapacitySectors)
        {
            std::ostringstream why;
            why << std::fixed << std::setprecision(1) << "the payload"
                << (guardZoneSectors > 0 ? " and guard need " : " needs ") << static_cast<double>(leastSectors) / 512.0
                << " MB before any UDF structure is written, and the disc holds " << capMB << " MB, so this image is "
                << static_cast<double>(leastSectors - discCapacitySectors) / 512.0 << " MB too big";
            if (guardZoneSectors > 0)
            {
                const int64_t roomSectors = discCapacitySectors - payloadSect;
                why << ". The guard asks for " << static_cast<double>(guardZoneSectors) / 512.0
                    << " MB of padding, and the payload leaves room for at most "
                    << static_cast<double>(roomSectors > 0 ? roomSectors : 0) / 512.0 << " MB";
            }
            if (allowOversize)
                LTRACE(LT_WARN, 2, "  capacity: " << why.str() << "; continuing because --allow-oversize was given");
            else
            {
                LTRACE(LT_ERROR, 2,
                       "  capacity: " << why.str() << ". " << (guardZoneSectors > 0 ? "Shrink the guard, use" : "Use")
                                      << " a larger disc, drop files, or pass --allow-oversize to build it anyway. "
                                         "Nothing has been written");
                return ExitCode::Output;
            }
        }
        else if (leastSectors + guardOverrunSectors + alignSectors + UDF_MARGIN_SECTORS > discCapacitySectors)
            // Clear of the lower bound, but inside the band the guard overrun and the UDF structures
            // decide. Saying "it fits" here would be a guess, so say what is actually known and let
            // the exact check at the end of the run settle it.
            LTRACE(LT_WARN, 2,
                   "  capacity: this will be close. "
                       << std::fixed << std::setprecision(1)
                       << static_cast<double>(discCapacitySectors - leastSectors) / 512.0 << " MB is left for the "
                       << (guardOverrunSectors > 0 ? "guard overrun (up to 16 MB) and the " : "")
                       << "UDF structures (about 4 MB, more on a larger disc). The finished image is measured against "
                          "the disc before this run ends");
        else
            LTRACE(LT_INFO, 2,
                   "  capacity: fits, with " << std::fixed << std::setprecision(1)
                                             << static_cast<double>(discCapacitySectors - leastSectors) / 512.0
                                             << " MB to spare before the UDF structures");
    }

    // An image this run makes and does not finish is removed: a refusal that comes while the image is written, such as
    // a path too long for the system after the files were copied, left an image of several MB that holds no disc. It
    // is made before the helper, so the helper has closed the image when it is removed. The .layerbreak.txt written
    // beside it goes with it, when this run made that as well.
    struct UnfinishedImage
    {
        std::string name;
        bool keep = false;
        bool sideFileExisted = true;
        bool quiet = false;       // the error already says the image is not kept, or name is a temporary name
        bool afterError = false;  // part of a mux that ends with its own error
        ~UnfinishedImage()
        {
            std::error_code ec;
            if (keep || name.empty())
                return;
            if (!sideFileExisted)
                std::filesystem::remove(fsPath(name + ".layerbreak.txt"), ec);
            // ** THE LINK OF AN UNFINISHED IMAGE STAYS. ** An image named by a symbolic link to a file that was not
            // there was written through the link, and when it was not finished the link itself was removed here,
            // with the line that the output was removed. The link is the user's: it stays. The file written through
            // it goes with the output this job made (KeepOldOutput), which says the line, once; where the name of
            // that file could not be worked out it stays, and that is said there.
            if (std::filesystem::is_symlink(fsPath(name), ec))
                return;
            if (keepAnotherFile(fsPath(name), afterError, name))
                return;
            if (removeOwnFile(fsPath(name), ec) && !quiet)
                noteRemovedOutput(name, afterError);
        }
    } unfinished;
    {
        std::error_code ec;
        if (!std::filesystem::exists(fsPath(outIso), ec))
        {
            unfinished.name = outIso;
            unfinished.sideFileExisted = std::filesystem::exists(fsPath(outIso + ".layerbreak.txt"), ec);
            unfinished.quiet = opt.tempName;
            unfinished.afterError = opt.partOfMux;
        }
    }
    BlurayHelper helper;
    if (!helper.open(outIso, DiskType::BLURAY, total, extraISOBlocks, opt.reproducibleHeader, layerBreakGuardMB,
                     layerBreakLbns, layerBreakGuardBeforeMB, discCapacitySectors > 0 ? discCapacitySectors * 2048 : 0,
                     defaultGuard))
    {
        LTRACE(LT_ERROR, 2, "Can't create output ISO " << outIso);
        return ExitCode::Output;
    }
    IsoWriter* iso = helper.isoWriter();
    if (iso == nullptr)  // not an image name: the callers give one (bdmvFolderToGuardedIso), and a crash is no answer
    {
        LTRACE(LT_ERROR, 2, "Can't create output ISO " << outIso << ": it is not named .iso");
        return ExitCode::Output;
    }
    if (!innerBefore.empty())
        iso->setLayerBreakGuards(innerBefore, innerAfter);
    // The volume label, as the direct ISO path sets it: "Blu-Ray" when none is given. Without --label, or with an empty
    // one, the image had a label of one space, which a file manager shows as a drive with no name.
    helper.setVolumeLabel(discLabel);

    // Emit "<pct>% complete" as the copy runs so the GUI progress bar advances. The copy is the slow
    // part (it may be reading an optical disc at only a few MB/s), so without this the bar sits at 0.0%
    // for the whole build and looks hung. Print only when the tenth-of-a-percent changes, so at most
    // ~1000 short lines are written regardless of the ISO size; std::endl flushes each so the GUI, which
    // reads stdout through a pipe, sees them live rather than after the buffer fills.
    // 16 MB: fewer syscalls and higher throughput on NVMe. Shares COPY_BUFFER_BYTES with the
    // capacity estimate above, which has to know how far ahead of a guard zone a write can land.
    vector<uint8_t> buf(COPY_BUFFER_BYTES);
    int64_t written = 0;
    int lastTenths = -1;
    // Per-file data ranges in absolute image sectors, aligned with `items`; used afterwards to map
    // each written guard pad back to the file (and playback position) it interrupted.
    struct FileRange
    {
        int64_t startLbn;
        int64_t endLbn;
        int64_t dataLbn;  // where the file's data begins: a stream file starts on a 64 KB boundary, past startLbn
    };
    vector<FileRange> ranges;
    ranges.reserve(items.size());
    int64_t restBytes = total;                                                      // this item and every one after it
    int64_t restStreams = std::count_if(items.begin(), items.end(), isStreamItem);  // of them, the stream files
    // the copy looks at a stop (imageCopyStopped); what follows it is short and ends at once, as before
    struct CopyStopWatch
    {
        CopyStopWatch() { setStopWatched(true); }
        ~CopyStopWatch() { setStopWatched(false); }
        CopyStopWatch(const CopyStopWatch&) = delete;
        CopyStopWatch& operator=(const CopyStopWatch&) = delete;
    };
    auto copyStopWatch = std::make_unique<CopyStopWatch>();
    for (auto& item : items)
    {
        // Layer-fit: start the file after the break instead of splitting it, when it fits there.
        // A folded 3D group is treated as one file here, which is what it is on the disc.
        // Only when the rest still fits behind the zone and, under --inner-only on more than two layers, the shares
        // stay even. The rest was checked under --inner-only only: a move leaves the end of the layer in front of the
        // zone unused, the capacity check above counts the data running on without that gap, and an image it said fits
        // came out too big after the whole copy. The rest counts the 64 KB start of each stream file and the overrun
        // of each zone still ahead, as the capacity check does; --inner-only keeps the reserve it sized its zones with.
        if (layerFit)
            iso->padOverZoneIfFileCrosses(
                item.size, discCapacitySectors, innerLayers > 0 ? restBytes : restBytes + restStreams * 31 * 2048,
                innerLayers > 2 ? overrunSectors : -1, isStreamItem(item), innerLayers > 0 ? 0 : overrunSectors);
        restBytes -= item.size;
        if (isStreamItem(item))
            --restStreams;
        const int64_t startLbn = iso->currentImageLBA();
        if (item.ssifGroup >= 0)
        {
            int64_t dataStartLbn = startLbn;
            if (!writeSsifGroup(iso, srcRoot, ssifGroups[item.ssifGroup], buf, written, total, lastTenths,
                                dataStartLbn))
                return imageCopyStopped() ? ExitCode::Stopped : ExitCode::Source;
            ranges.push_back({dataStartLbn, iso->currentImageLBA(), dataStartLbn});
            continue;
        }
        File in;
        if (!in.open(item.full.c_str(), File::ofRead))
        {
            LTRACE(LT_ERROR, 2, "Can't read " << item.full);
            return ExitCode::Source;
        }
        // freed on every way out of the copy: a stop, like a write error before it, left it behind
        const std::unique_ptr<ISOFile> out(iso->createFile());
        // the image is the output: an entry of it that cannot be made or written ended with 2, as a source does (#74)
        if (!out->open(item.rel.c_str(), File::ofWrite))
            throw OutputError("Can't add " + item.rel + " to the image");
        const int64_t dataLbn = iso->currentImageLBA();
        int n;
        int64_t copied = 0;
        while ((n = in.read(buf.data(), static_cast<uint32_t>(buf.size()))) > 0)
        {
            if (imageCopyStopped())
                return ExitCode::Stopped;
            if (out->write(buf.data(), static_cast<uint32_t>(n)) < 0)
            {
                LTRACE(LT_ERROR, 2, "Write error on " << item.rel);
                return ExitCode::Output;
            }
            copied += n;
            written += n;
            if (total > 0)
            {
                // The copy stops at 99.9 percent: the file system is still to be written and the size checked, and
                // either can fail. 100.0 is printed when the image is finished (reportJobComplete).
                const int tenths = (std::min)(
                    999, static_cast<int>(static_cast<double>(written) / static_cast<double>(total) * 1000.0));
                if (tenths != lastTenths)
                {
                    lastTenths = tenths;
                    cout << tenths / 10 << '.' << tenths % 10 << "% complete" << std::endl;
                }
            }
        }
        out->close();
        in.close();
        // A read that fails part way, a scratched disc or a mount that drops, ended the loop above as if the file had
        // ended there: the file went into the image short and the run finished as if nothing had happened. A 3D
        // group (writeSsifGroup) already stopped on it.
        if (n < 0 || copied != item.size)
        {
            LTRACE(LT_ERROR, 2,
                   "Error: " << item.full << " could not be read in full (" << copied << " of " << item.size
                             << " bytes), so the image is not finished and cannot be used.");
            return ExitCode::Source;
        }
        ranges.push_back({startLbn, iso->currentImageLBA(), dataLbn});
    }
    copyStopWatch.reset();
    if (imageCopyStopped())  // asked for with the last block
        return ExitCode::Stopped;
    LTRACE(LT_INFO, 2,
           "Finishing the image: writing the last folders and files and the file system"
               << (discCapacitySectors > 0 ? ", and checking that it fits the disc..." : "..."));
    // Lay down the standard BD folder skeleton (empty META/BDJO/JAR/AUXDATA, CERTIFICATE, and the BACKUP
    // sub-tree), exactly as tsMuxeR's own BD authoring does via the same call. createDir() is idempotent,
    // so folders that already hold copied content are left untouched.
    if (hasBdmv)
        helper.createBluRayDirs();
    // The BACKUP copies go behind everything else, and before the pads are read, as their writing can lay one
    iso->writeDeferredFiles();

    const auto pads = iso->layerBreakPads();  // copy: helper.close() finalizes the writer
    int64_t mirrorFrom = 0, mirrorTo = 0;     // the sectors the metadata mirror took out of the data, if any
    const bool mirrorInData = iso->mirrorGap(mirrorFrom, mirrorTo);
    helper.close();

    // Human-readable map of every guard pad: which break, how much fill on each side, which file it
    // interrupted, and (for stream files) the playback time. Printed to the log AND written as a
    // sidecar "<out.iso>.layerbreak.txt" so verification tools know where to look on the disc.
    if (!pads.empty())
    {
        auto isM2ts = [](const string& s)
        {
            if (s.size() < 5)
                return false;
            string ext = s.substr(s.size() - 5);
            for (auto& c : ext) c = static_cast<char>(tolower(c));
            return ext == ".m2ts";
        };
        std::ostringstream side;
        side << "tsMuxeR layer break map (sectors of 2048 bytes)\n";
        // the image's own name: over an existing image, outIso is the temporary name, gone after the swap
        side << "image: " << shownOutputName(outIso) << "\n";
        for (const auto& pad : pads)
        {
            // The fill can start past the break: a break below the first data sector (warned about when it is read),
            // or a write that stood inside the zone already. Then all of it lies after the break, and the "before"
            // came out negative.
            const int64_t fillAtBreak = (std::max)(pad.padStartLbn, static_cast<int64_t>(pad.breakLbn));
            const double beforeMB = static_cast<double>(fillAtBreak - pad.padStartLbn) / 512.0;
            const double afterMB = static_cast<double>(pad.padEndLbn - fillAtBreak) / 512.0;
            std::ostringstream line;
            line << "break " << pad.breakLbn << ": zeros " << pad.padStartLbn << " .. " << pad.padEndLbn << " ("
                 << std::fixed << std::setprecision(1) << beforeMB << " MB before + " << afterMB << " MB after)";
            string loc;
            for (size_t j = 0; j < items.size() && loc.empty(); ++j)
            {
                if (pad.padStartLbn > ranges[j].startLbn && pad.padStartLbn < ranges[j].endLbn)
                {
                    // pad splits this file; in-file offset excludes any earlier pads inside the same file
                    int64_t off = (pad.padStartLbn - ranges[j].dataLbn) * 2048;
                    for (const auto& p2 : pads)
                        if (p2.padStartLbn > ranges[j].startLbn && p2.padStartLbn < pad.padStartLbn)
                            off -= (p2.padEndLbn - p2.padStartLbn) * 2048;
                    if (mirrorInData && mirrorFrom >= ranges[j].dataLbn && mirrorFrom < pad.padStartLbn)
                        off -= (mirrorTo - mirrorFrom) * 2048;
                    loc = "inside " + items[j].rel + " at file offset " + std::to_string(off);
                    uint64_t pcr0 = 0, pcrX = 0;
                    if (isM2ts(items[j].rel) && findM2tsPcrMedian(items[j].full, 0, +1, &pcr0) &&
                        findM2tsPcrMedian(items[j].full, off, -1, &pcrX) && pcrX >= pcr0)
                    {
                        const auto sec = static_cast<int64_t>((pcrX - pcr0) / 90000);
                        std::ostringstream ts;
                        ts << sec / 3600 << ":" << std::setw(2) << std::setfill('0') << (sec / 60) % 60 << ":"
                           << std::setw(2) << std::setfill('0') << sec % 60;
                        loc += ", playback time about " + ts.str();
                    }
                }
                else if (pad.padEndLbn == ranges[j].startLbn)
                    loc = "between files; " + items[j].rel + " starts on the next layer";
            }
            if (loc.empty())
                loc = "location not matched to a file";
            LTRACE(LT_INFO, 2, "  " << line.str());
            LTRACE(LT_INFO, 2, "    " << loc);
            side << line.str() << "\n  " << loc << "\n";
        }
        std::ofstream sideFile(fsPath(outIso + ".layerbreak.txt"), std::ios::binary);
        if (sideFile)
            sideFile << side.str();
    }
    // Now the exact answer. The estimate above had to reserve a margin for the UDF structures and
    // the guard overrun; the finished file needs no estimate, so measure it. This is also what
    // catches anything the model above does not know about, instead of leaving it to a failed burn.
    if (discCapacitySectors > 0)
    {
        int64_t isoBytes = -1;
        File img;
        if (img.open(outIso.c_str(), File::ofRead))
        {
            isoBytes = img.size();
            img.close();
        }
        if (isoBytes < 0)
            LTRACE(LT_WARN, 2, "  capacity: cannot re-open the finished image, so its size was not checked");
        else
        {
            const int64_t capBytes = discCapacitySectors * 2048;
            const double diffMB = static_cast<double>(isoBytes - capBytes) / (1024.0 * 1024.0);
            if (isoBytes > capBytes)
            {
                // The image is kept either way: it took a long time to write and deleting a user's
                // output to make a point would be worse than telling them plainly.
                if (allowOversize)
                    LTRACE(LT_WARN, 2,
                           "  capacity: the image is " << std::fixed << std::setprecision(2) << diffMB
                                                       << " MB TOO BIG for the disc and will not burn; kept because "
                                                          "--allow-oversize was given");
                else
                {
                    LTRACE(LT_ERROR, 2,
                           "  capacity: the image is " << std::fixed << std::setprecision(2) << diffMB
                                                       << " MB TOO BIG for the disc and will not burn (" << isoBytes
                                                       << " bytes against " << capBytes << ")."
                                                       << (opt.keepTooBigImage ? " It was kept at " + outIso : ""));
                    unfinished.keep = opt.keepTooBigImage;
                    unfinished.quiet = true;  // the mux's error says the image is not kept
                    if (sizeRefused)
                        *sizeRefused = true;
                    return ExitCode::Output;
                }
            }
            else
                LTRACE(LT_INFO, 2,
                       "  capacity: the image fits the disc, with " << std::fixed << std::setprecision(2) << -diffMB
                                                                    << " MB to spare");
        }
    }
    else if (opt.layerBreakLbns.empty())
        reportBd50Layout(outIso, "--disc-size=bd100", "--disc-size=32585728s");
    if (opt.beforeSuccess)
        stopBeforeCommit();  // (see buildIsoKeepingOld): a stop removes the image, and its map
    unfinished.keep = true;
    // Written in place over an image that was there (--bdmv-to-iso), an image with no pads left the layer break map of
    // the old image beside it, which described a disc that was no longer there. Over a temporary name (KeepOldOutput)
    // the old map is removed when the new image takes the old one's place.
    if (pads.empty() && unfinished.name.empty() && !opt.tempName)
    {
        std::error_code ec;
        std::filesystem::remove(fsPath(outIso + ".layerbreak.txt"), ec);
    }
    if (opt.beforeSuccess)
        opt.beforeSuccess();
    if (!opt.partOfMux)  // a mux prints it with its own success
        reportJobComplete();
    LTRACE(LT_INFO, 2, "bdmv-to-iso complete -> " << shownOutputName(outIso));
    return 0;
}

// Say so when a track lost data on the way through.
//
// A track read under a codec name that does not match what is actually in it does not fail. The
// reader hunts for the next frame it recognises, throws away everything in between, and the run
// ends with "Demux complete", exit 0, and a file that probes as healthy. Measured on a Blu-ray
// TrueHD track carrying an AC-3 compatibility core, asked for as A_MLP: 1,841,388 bytes out of
// 12,177,210, which decodes 1.54 seconds of a 39.87 second track. Every label on that file is
// correct. Nothing on screen said that six sevenths of it had been dropped, because the only sign
// was 375 "Resync stream" lines scattered through the log.
//
// MEASURED AT THE END, from what the readers actually did, rather than predicted from the meta
// file. Three attempts to predict it were built and all three were withdrawn: each read the
// container up front to decide, and that read is exactly what tsMuxeR's shared streaming reader
// cannot afford, so each broke joins or refused correct input. An outcome cannot false refuse.
//
// A WARNING RATHER THAN A REFUSAL. What could be read is a usable output, and a refusal would lose
// that part as well: a stream read as the wrong codec, or one with damaged bytes, is muxed as far as
// it can be read. What was missing is the size of the loss, and that is the part worth adding.
//
// The threshold is any loss at all, after the first frame is found. That needs no tuning: 48
// correct sources measured here lose exactly zero bytes, and the 32 that begin part way through a
// frame account for all of their skip before the first sync, which getLostSize does not count.
// One line per track that lost data, and the explanation ONCE.
//
// ** THE EXPLANATION USED TO BE REPEATED PER TRACK, AND THAT GETS WORSE THE MORE TRACKS ARE
// AFFECTED. ** Measured: a six track job printed six warnings of 427 characters
// each, 2,562 in total, identical apart from the first 55 - about 32 lines of near duplicate prose
// on an 80 column console, in which the six facts that actually differ are the least visible part.
// A six track Blu-ray demux is an everyday job, and the signal to noise ratio FELL as the number of
// affected tracks rose, which is the wrong direction.
//
// A SINGLE track still prints exactly the sentence it always did: that is the common case, and the
// suite asserts its shape.
// ** A SPLIT PART THAT CANNOT DECODE ON ITS OWN, WRITTEN WITHOUT A WORD. **
//
// H.264 carries its parameter sets once at the start unless asked otherwise, and splitting cuts the
// stream into files that each have to stand alone. Every part after the first therefore refers to a
// parameter set that is not in it. Measured on an ordinary 11 MB source split at 3 MB: the first
// part decodes 203 frames and the other three fail with "non-existing PPS 0 referenced", while
// tsMuxeR reports "Mux successful complete". On a Blu-ray that is three unplayable clips out of
// four.
//
// contSPS already exists and the help already calls it recommended for BD muxing. What was missing
// is anything telling the user that this particular job needed it. Nothing here changes an output
// byte: it is a warning, and the worst a mistake in it can do is print a line that did not apply.
//
// It stays quiet when the source already repeats its parameter sets per GOP, because then each part
// carries its own and the option is not needed.
// --dv-profile is read by the Matroska muxer and by nothing else, so on any other output it was
// accepted, did nothing, and said nothing: measured, the transport stream produced with it is md5
// identical to the one produced without it. Say so, rather than leave the user believing a
// conversion happened. A warning and not a refusal, following the split options, which are also
// simply not implemented for one output and now say so instead of ignoring the request.
static void reportDvProfileIgnored(const MuxerManager& muxerManager, const char* outputName)
{
    // The option, not the text of the line: a label holding "--dv-profile" gave this warning.
    bool given = false;
    for (const std::string& token : splitQuotedStr(muxerManager.getMuxOpts().c_str(), ' '))
        if (const vector<string> option = splitOption(trimStr(token)); !option.empty() && option[0] == "--dv-profile")
            given = true;
    if (!given)
        return;
    LTRACE(LT_WARN, 2,
           "Warning: --dv-profile was ignored, because it applies to Matroska output only and this is "
               << outputName
               << ". Matroska has to carry a dual layer Dolby Vision source in ONE track, and the option "
                  "chooses how its metadata is written when that happens. A disc and a transport stream "
                  "carry the two layers as two streams, the way the source disc does, so there is nothing "
                  "to convert. The output is byte for byte what it would have been without the option.");
}

// Options that do nothing for the output at hand were ignored without a word: --auto-chapters outside a disc, chapter
// times on a demux, the Matroska title, track names and flags outside a Matroska file, and a track of a kind the
// Matroska file name leaves out (.mka for sound, .mks for subtitles).
static void reportOptionsIgnored(const MuxerManager& muxerManager, const int autoChapterLen, const bool disc,
                                 const bool demux, const bool chaptersGiven, const std::string& mkvExt)
{
    if (autoChapterLen > 0 && !disc)
        LTRACE(LT_WARN, 2,
               "Warning: --auto-chapters is used for a Blu-ray or AVCHD only, and is ignored for this output. Give "
               "the chapter times with --custom-chapters instead: a Matroska file writes them, and --split-chapters "
               "splits at them.");
    if (demux && chaptersGiven)
        LTRACE(LT_WARN, 2,
               "Warning: --custom-chapters and --chapters-file are not used on a demux. A demux writes chapters.txt "
               "from the source's own chapters only.");
    if (mkvExt.empty())
    {
        bool title = false;
        for (const std::string& token : splitQuotedStr(muxerManager.getMuxOpts().c_str(), ' '))
            if (const vector<string> option = splitOption(trimStr(token)); !option.empty() && option[0] == "--title")
                title = true;
        if (title)
            LTRACE(LT_WARN, 2,
                   "Warning: --title is written into a Matroska file only, and is ignored for this output.");
        for (const StreamInfo& si : muxerManager.getStreamInfo())
            for (const char* name : {"track-name", "hearing-impaired", "visual-impaired", "text-descriptions",
                                     "original", "commentary", "enabled"})
                if (si.m_addParams.count(name))
                    LTRACE(LT_WARN, 2,
                           "Warning: " << name << " is written into a Matroska file only, and is ignored for track "
                                       << si.m_streamReader->getStreamIndex() << " of this output.");
        return;
    }
    const char kind = mkvExt == "MKA" ? 'A' : mkvExt == "MKS" ? 'S' : 0;
    if (kind == 0)
        return;
    for (const StreamInfo& si : muxerManager.getStreamInfo())
        if (!si.m_codec.empty() && si.m_codec[0] != kind && (si.m_codec[0] == 'V' || si.m_codec[0] == 'A'))
        {
            LTRACE(LT_WARN, 2,
                   "Warning: the output is named ." << strToLowerCase(mkvExt) << ", the name of a Matroska file of "
                                                    << (kind == 'A' ? "sound" : "subtitles") << " only, and track "
                                                    << si.m_streamReader->getStreamIndex() << " is "
                                                    << (si.m_codec[0] == 'V' ? "video" : "audio")
                                                    << ". Name it .mkv so that a player expects every track.");
            return;
        }
}

// A single layer Dolby Vision stream (profile 8) on a disc: the Dolby Vision data travels inside the HDR10 picture,
// and a UHD Blu-ray player takes Dolby Vision from two layers only, so the disc plays as its HDR10, SDR or HLG base.
// The disc is written as asked; this only says so, which was left to be found out on a television. A disc with an
// enhancement layer on its own PID (0x1015) is a dual layer disc, whichever of the two is listed first, and then
// nothing is said: that includes a minimal enhancement layer made from a profile 8 file. A second video that is no
// layer, such as a plain 1080p picture beside a 4K profile 8.1 one, goes to a PID of its own and the disc still plays
// as the base: it was counted as a layer, and the warning was not given. Profile 5 has no such base and is warned about
// by the reader itself.
static void reportSingleLayerDvOnDisc(const MuxerManager& muxerManager)
{
    for (const AbstractMuxer* muxer : {muxerManager.getMainMuxer(), muxerManager.getSubMuxer()})
        if (const auto* ts = dynamic_cast<const TSMuxer*>(muxer))
            for (const auto& [pid, info] : ts->getPidList())
                if (info.isDvEnhancement)
                    return;
    for (const StreamInfo& si : muxerManager.getStreamInfo())
    {
        if (si.m_codec.empty() || si.m_codec[0] != 'V' || si.m_streamReader == nullptr ||
            si.m_streamReader->isSecondary() || si.m_isSubStream)
            continue;
        const auto* hevc = dynamic_cast<const HEVCStreamReader*>(si.m_streamReader);
        if (hevc == nullptr || si.m_streamReader->getStreamHDR() != 4)
            continue;
        int profile = 0;
        int compatibility = 0;
        // A merged dual layer track given on one line (no subTrack=) goes to the disc as one stream, its enhancement
        // layer beside its base on the same PID, where a player does not look for it. It was called single layer
        // profile 8, which it is not, and the way to a dual layer disc was not named.
        if (hevc->holdsDvEnhancementLayer())
        {
            hevc->doViProfileAndCompatibility(true, profile, compatibility);
            // subTrack= takes the layers apart in a container only: on a stream file of its own it is refused (#58)
            const bool streamFile = si.m_pid == 0;
            LTRACE(LT_WARN, 2,
                   "Warning: the video track holds both layers of a dual layer Dolby Vision stream (profile "
                       << profile
                       << "), and on one meta line it goes to the disc as one stream. A UHD Blu-ray player takes the "
                          "enhancement layer from a stream of its own only, so this disc plays as HDR10. For a dual "
                          "layer disc give the track on two lines, one with subTrack=1 (the base layer) and one with "
                          "subTrack=2 (the enhancement layer)"
                       << (streamFile ? ", which needs the track of a container: mux the stream file to an MKV file "
                                        "first, and give that file's track with track=1 on both lines."
                                      : "."));
            return;
        }
        hevc->doViProfileAndCompatibility(false, profile, compatibility);
        if (compatibility == 0)
            continue;
        const char* base = compatibility == 2 ? "SDR" : compatibility == 4 ? "HLG" : "HDR10";
        // The second layer is made for such a track with an HDR10 base (METADemuxer::addDvLayers), and where it was
        // not, a line said why; but a track that comes in a way no layer is made for went to the disc without a
        // word on it, and the disc played as HDR10 as before.
        const bool unsaid = compatibility == 1 && muxerManager.dvLayerLeftUnsaid();
        LTRACE(LT_WARN, 2,
               "Warning: the video is single layer Dolby Vision (profile "
                   << profile
                   << "). A UHD Blu-ray player plays Dolby Vision from "
                      "two layers only, so this disc plays as "
                   << base << "."
                   << (unsaid ? " The second layer that keeps Dolby Vision on a disc is made for a track of "
                                "3840x2160 from one Matroska, MP4 or transport stream file: not for a join of "
                                "files, a playlist, or a video file without a container."
                              : ""));
        return;
    }
}

// HLG video (transfer characteristics 18) on a Blu-ray or AVCHD disc. The playlist and clip information of a disc have
// no dynamic range for HLG (they know SDR, HDR10 and Dolby Vision): the stream is marked as SDR with its colours
// (composeStreamCodingInfo), and a disc player shows it as SDR. It went onto the disc without a word. The disc is
// written as asked; this only says so, once for each track. H.264 is asked as well: its VUI gives the same value. A
// Dolby Vision stream with an HLG base is asked too: the disc marks it as Dolby Vision, but a player without Dolby
// Vision plays its HLG base, and so does a UHD Blu-ray player for single layer Dolby Vision (above). Transfer 14 and 15
// are the SDR transfer of BT.2020 (the reader takes them as SDR in markHdr10ByMasteringSei), so they are not HLG here.
static void reportHlgOnDisc(const MuxerManager& muxerManager)
{
    for (const StreamInfo& si : muxerManager.getStreamInfo())
    {
        if (si.m_codec.empty() || si.m_codec[0] != 'V' || si.m_isSubStream)
            continue;
        const auto* video = dynamic_cast<const MPEGStreamReader*>(si.m_streamReader);
        uint8_t primaries = 0, transfer = 0, matrix = 0;
        if (video == nullptr || !video->getColourDesc(primaries, transfer, matrix) || transfer != 18)
            continue;
        const auto trackParam = si.m_addParams.find("track");
        std::ostringstream who;
        if (trackParam != si.m_addParams.end() && !trackParam->second.empty())
            who << "track " << trackParam->second << " of ";
        who << (si.m_fullStreamName.empty() ? ("\"" + si.m_streamName + "\"") : si.m_fullStreamName);
        const bool dv = si.m_streamReader->getStreamHDR() == 4;
        LTRACE(LT_WARN, 2,
               "Warning: the video of " << who.str() << " is " << (dv ? "Dolby Vision with an HLG picture" : "HLG")
                                        << " (transfer characteristics 18). A disc has no HLG dynamic range, "
                                        << (dv ? "and a player that plays the HLG picture shows it as SDR."
                                               : "so the disc marks it as SDR and a player shows it as SDR.")
                                        << " The disc is written as asked.");
    }
}

// --disc-size is checked before the mux against an estimate, the sources and five per cent, which counts neither a
// layer break guard, nor the null packets of a constant bitrate, nor the file system. The window promises that the
// finished size is checked against the disc and that it warns when it does not fit, and nothing did. The finished image
// is measured now, or for a disc folder the files in it; a folder becomes slightly larger as an image, by its file
// system.
// A disc is burnt from an image, which adds its file system to the files: a folder of 39,618,392 bytes was
// "within" 40,000,000 while the image of the same job is 41,353,216. The image is reckoned as IsoWriter lays
// it out: 640 KB in front, the metadata area and its mirror, the files in whole sectors, a 64 KB block to align,
// and 576 KB at the end, in whole blocks of 64 KB. It is the size of an .iso output of the same job; an image made
// from the folder with --bdmv-to-iso reserves more metadata and is somewhat larger. `size` is the bytes of the files,
// `sectorBytes` the same with each file in whole sectors.
static int64_t imageOfDiscFolder(const int64_t size, const int64_t sectorBytes, const int64_t extraIsoBlocks)
{
    const int64_t meta = IsoWriter::metadataBlocks(size, extraIsoBlocks) * ALLOC_BLOCK_SIZE;
    return static_cast<int64_t>(
        roundUp64(static_cast<uint64_t>(static_cast<int64_t>(METADATA_START_ADDR) * SECTOR_SIZE + 2 * meta +
                                        sectorBytes + ALLOC_BLOCK_SIZE + 1024 * 512 + ALLOC_BLOCK_SIZE),
                  ALLOC_BLOCK_SIZE));
}

static int64_t g_scanExtraIsoBlocks = 0;  // what the scanned job reserves in an image, for printScanSummary

static void reportFinishedDiscSize(const std::string& outputRoot, const int64_t discLimit, const int64_t extraIsoBlocks)
{
    if (discLimit <= 0)
        return;
    int64_t size = 0;
    int64_t sectorBytes = 0;  // each file in whole sectors, as an image holds it
    const bool image = strEndWith(strToLowerCase(outputRoot), ".iso");
    if (image)
        size = static_cast<int64_t>(getFileSize(outputRoot));
    else
    {
        // Only what the disc holds: the BDMV and CERTIFICATE folders. Every file in the output folder was counted, so a
        // source kept there put a disc of 2.4 MB over a limit of 3 MB.
        for (const char* sub : {"BDMV", "CERTIFICATE"})
        {
            std::vector<std::string> files;
            findFilesRecursive(outputRoot + getDirSeparator() + sub + getDirSeparator(), "*", &files);
            // in a run that writes nothing (--scan) the files are the ones that were only counted
            if (dryRun::enabled())
            {
                std::string prefix = outputRoot + "/" + sub + "/";
                std::replace(prefix.begin(), prefix.end(), '\\', '/');
                for (const auto& [name, counted] : dryRun::files())
                    if (name.compare(0, prefix.size(), prefix) == 0)
                        files.push_back(name);
            }
            for (const std::string& f : files)
            {
                const auto bytes = static_cast<int64_t>(getFileSize(f));
                size += bytes;
                sectorBytes += static_cast<int64_t>(roundUp64(static_cast<uint64_t>(bytes), SECTOR_SIZE));
            }
        }
    }
    if (image)
    {
        if (size > discLimit)
            LTRACE(LT_WARN, 2,
                   "Warning: the finished image is " << size << " bytes, more than the " << discLimit
                                                     << " bytes of --disc-size, so it does not fit that disc.");
        else
            LTRACE(LT_INFO, 2,
                   "The finished image is " << size << " bytes, within the " << discLimit << " bytes of --disc-size.");
        return;
    }
    const int64_t imageEstimate = imageOfDiscFolder(size, sectorBytes, extraIsoBlocks);
    if (imageEstimate > discLimit)
        LTRACE(LT_WARN, 2,
               "Warning: the files of the finished disc folder come to "
                   << size << " bytes, and an image of them, with its file system, to about " << imageEstimate
                   << " bytes, more than the " << discLimit << " bytes of --disc-size, so it does not fit that disc.");
    else
        LTRACE(LT_INFO, 2,
               "The files of the finished disc folder come to "
                   << size << " bytes, and an image of them, with its file system, to about " << imageEstimate
                   << " bytes, within the " << discLimit << " bytes of --disc-size.");
}

static void reportSplitWithoutParameterSets(const MuxerManager& muxerManager)
{
    const auto mainMuxer = dynamic_cast<TSMuxer*>(muxerManager.getMainMuxer());
    // A cut that begins after the start is one too, a demux of one as well: it begins after the parameter sets of the
    // source. Not a Matroska file, whose CodecPrivate holds them.
    const bool split = mainMuxer != nullptr && mainMuxer->isSplitting();
    const bool cut =
        muxerManager.getCutStart() > 0 && dynamic_cast<MatroskaMuxer*>(muxerManager.getMainMuxer()) == nullptr;
    if (!split && !cut)
        return;

    for (const StreamInfo& si : muxerManager.getStreamInfo())
    {
        // Every other H.264 stream now gets its parameter sets at the start of each part (h264StreamReader.cpp,
        // newFileNeedsSpsPps). The second view of a 3D stream keeps the old rule, so only it can still be affected.
        const auto reader = dynamic_cast<H264StreamReader*>(si.m_streamReader);
        if (reader == nullptr || !reader->isSubStream() || reader->spsPpsRepeatedInStream())
            continue;
        const std::string name = si.m_fullStreamName.empty() ? ("\"" + si.m_streamName + "\"") : si.m_fullStreamName;
        if (split)
            LTRACE(LT_WARN, 2,
                   "Warning: " << name
                               << " (the second view of a 3D stream) was split, and its parameter sets appear only "
                                  "once at the start, so every part after the first refers to a parameter set it does "
                                  "not contain and will not decode on its own. Add contSPS to that line to repeat them "
                                  "before each key frame. The parts already written are affected; this is not a "
                                  "warning about the next run.");
        else
            LTRACE(LT_WARN, 2,
                   "Warning: " << name
                               << " (the second view of a 3D stream) was cut, and its parameter sets appear only once "
                                  "at the start of the source, before --cut-start, so the output refers to a parameter "
                                  "set it does not contain and its second view will not decode. Add contSPS to that "
                                  "line to repeat them before each key frame. The output already written is affected; "
                                  "this is not a warning about the next run.");
    }
}

// ** A TRACK THAT PRODUCED NOTHING USED TO SAY NOTHING. **
//
// The codec on a meta line is taken as fact and nothing checks it against the file. Naming the
// wrong one is quiet in every direction:
//
//   A_AC3 on an H.264 stream      exit 0, no output, no message
//   A_DTS on an H.264 stream      exit 0, no output, no message
//   V_MPEG4/ISO/AVC on a TRUE-HD  exit 0, a 17 MB file, "Processed 0 video frames"
//
// A coreless TRUE-HD named A_AC3 is the same fault wearing a disguise: the AC-3 reader scans a
// stream that has no AC-3 in it, finds nothing, and takes minutes to find nothing, while the same
// file named A_MLP muxes in two seconds.
//
// Nothing here guesses what the codec should have been. It reports what happened: this track was
// read and no frame of the codec it was named as came out of it.
// A mux that stops before it has read its sources used to print "Mux successful complete" and
// exit 0. One report had 584 of 148368 frames written, no output file at all, that message, and a
// progress line stuck at 87.3 percent. The figure was there the whole time and nothing asked it.
//
// getDemuxedSize over totalSize is exactly what the progress line shows. Measured on complete jobs
// it reaches 100.0 percent, including a job that takes one track out of a container and a job whose
// source file is truncated, because a short file is still read to its end.
//
// A deliberately partial job is left alone: --cut-start and --cut-end stop early because they were
// asked to. Splitting is not excluded, since a split job reads everything it was given.
// ** AN OUTPUT THAT IS ONE OF THE SOURCES IS REFUSED BEFORE ANYTHING IS WRITTEN. ** The output was opened for writing,
// which empties it, while the same file was still to be read: a transport stream given as its own output kept 4 of its
// 25 MB and a Matroska file was cut at 6 MB, and both runs ended with an error over a source that was gone. Names are
// compared as the system does, so another case, other slashes or a relative path are the same file.
// The sources are every file a track reads, not only the names on its line: a playlist line names the .mpls, and
// its clips were not compared, so an M2TS output named as one of them, or a disc written into the folder of the
// disc it reads, wrote over a clip while it was being read. A disc output writes into its BDMV and CERTIFICATE
// folders, so a source inside those is refused as well.
// Whether two names are one file is asked of the drive: a drive has its own rule for capital letters, and a file can be
// named by a link, by its short name or by a network path.

// The numbers the system gives a file or a folder. Two names with other numbers are not one file; the same numbers are
// asked about once more (KnownFile), as some drives do not keep them apart.
struct FileNumbers
{
    bool known = false;
    uint64_t drive = 0;
    uint64_t file = 0;

    explicit FileNumbers(const std::filesystem::path& p)
    {
#ifdef _WIN32
        const HANDLE h =
            CreateFileW(p.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            return;
        BY_HANDLE_FILE_INFORMATION info{};
        known = GetFileInformationByHandle(h, &info) != 0;
        drive = info.dwVolumeSerialNumber;
        file = static_cast<uint64_t>(info.nFileIndexHigh) << 32 | info.nFileIndexLow;
        CloseHandle(h);
#else
        struct stat info = {};
        known = stat(p.c_str(), &info) == 0;
        drive = static_cast<uint64_t>(info.st_dev);
        file = static_cast<uint64_t>(info.st_ino);
#endif
    }
    [[nodiscard]] bool differ(const FileNumbers& other) const
    {
        return known && other.known && (drive != other.drive || file != other.file);
    }
};

// A path put together from an output and a name, in the form Windows takes a long one in (windowsPath)
static std::filesystem::path longPath(std::filesystem::path p)
{
#ifdef _WIN32
    static constexpr size_t LONGEST_PLAIN = 247;
    if (p.native().size() > LONGEST_PLAIN)
        return fsPath(toUtf8(p.c_str()));
#endif
    return p;
}

// A folder or file that is there, with its numbers read once, to be compared with many others
struct KnownFile
{
    std::filesystem::path path;
    FileNumbers numbers;

    explicit KnownFile(std::filesystem::path p) : path(longPath(std::move(p))), numbers(path) {}
    [[nodiscard]] bool is(const KnownFile& other) const
    {
        std::error_code ec;
        return !numbers.differ(other.numbers) && std::filesystem::equivalent(path, other.path, ec) && !ec;
    }
};

// Whether child is the folder parent or anything in it. A parent that is not there holds nothing.
static bool pathIsInside(const std::filesystem::path& child, const KnownFile& parent)
{
    std::error_code ec;
    std::filesystem::path at = std::filesystem::absolute(child, ec);
    if (!ec)
        at = std::filesystem::weakly_canonical(at, ec);
    if (ec)
        return false;
    for (;; at = at.parent_path())
    {
        if (KnownFile(at).is(parent))
            return true;
        if (!at.has_relative_path())
            return false;
    }
}

// ** THE PARTS OF A SPLIT OUTPUT IN A FOLDER. ** They are named name.split.<number>.ext after the output name.ext. A
// name that differs from that in its letters only is a part where the drive finds the file by the name the output
// gives it, and the folder has no file of that very name: one drive takes two such names for one file, another keeps
// them apart, and which letters go together differs from drive to drive. ours: the name the output gives the part.
struct SplitPart
{
    std::filesystem::path file;
    std::filesystem::path::string_type ours;
};
static std::vector<SplitPart> splitPartsIn(const std::filesystem::path& dir, const std::filesystem::path& stem,
                                           const std::filesystem::path& ext, std::error_code& ec)
{
    using Name = std::filesystem::path::string_type;
    using Char = Name::value_type;
    static constexpr char MIDDLE[] = ".split.";
    static constexpr size_t MIDDLE_SIZE = sizeof(MIDDLE) - 1;
    const auto isMiddle = [](const Name& name, const size_t at)
    {
        for (size_t i = 0; i < MIDDLE_SIZE; ++i)
            if (const Char c = name[at + i]; c != static_cast<Char>(MIDDLE[i]) &&
                                             (MIDDLE[i] == '.' || c != static_cast<Char>(MIDDLE[i] - 'a' + 'A')))
                return false;
        return true;
    };
    // Names of plain ASCII letters only can be one name to a drive only where they are the same but for capitals; the
    // drive is not asked about any other. Which other letters go together only the drive knows.
    const auto mayBeOneName = [](const Name& a, const Name& b)
    {
        const auto plain = [](const Char c) { return static_cast<uint32_t>(c) < 128; };
        if (!std::all_of(a.begin(), a.end(), plain) || !std::all_of(b.begin(), b.end(), plain))
            return true;
        const auto low = [](const Char c)
        { return c >= static_cast<Char>('A') && c <= static_cast<Char>('Z') ? static_cast<Char>(c - 'A' + 'a') : c; };
        return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                          [&](const Char x, const Char y) { return low(x) == low(y); });
    };
    Name prefix = stem.native();
    for (const char* c = MIDDLE; *c != 0; ++c) prefix += static_cast<Char>(*c);
    std::vector<SplitPart> parts;
    std::vector<Name> spelled;
    std::set<Name> names;
    std::filesystem::directory_iterator it(dir, ec);
    for (; !ec && it != std::filesystem::directory_iterator(); it.increment(ec))
    {
        const Name name = it->path().filename().native();
        size_t at = name.size() < MIDDLE_SIZE ? 0 : name.size() - MIDDLE_SIZE;
        while (at > 0 && !isMiddle(name, at)) --at;
        if (at == 0)
            continue;
        // a number as it is written for a part: from 1, without a 0 in front, no larger than an int
        size_t end = at + MIDDLE_SIZE;
        int64_t value = 0;
        while (end < name.size() && name[end] >= static_cast<Char>('0') && name[end] <= static_cast<Char>('9') &&
               value <= INT32_MAX)
            value = value * 10 + static_cast<int64_t>(name[end++] - static_cast<Char>('0'));
        if (value == 0 || value > INT32_MAX || name[at + MIDDLE_SIZE] == static_cast<Char>('0'))
            continue;
        const Name ours = prefix + name.substr(at + MIDDLE_SIZE, end - at - MIDDLE_SIZE) + ext.native();
        if (!mayBeOneName(name, ours))
            continue;
        names.insert(name);
        // the name without its number: whether the drive takes it for that of the output is the same for each number
        parts.push_back({longPath(it->path()), ours});
        spelled.push_back(name.substr(0, at + MIDDLE_SIZE) + static_cast<Char>('/') + name.substr(end));
    }
    std::vector<SplitPart> own;
    std::map<Name, bool> oneName;
    for (size_t i = 0; i < parts.size(); ++i)
    {
        const SplitPart& part = parts[i];
        bool is = part.file.filename().native() == part.ours;
        if (!is && names.count(part.ours) == 0)
        {
            if (const auto asked = oneName.find(spelled[i]); asked != oneName.end())
                is = asked->second;
            else
            {
                const KnownFile there(part.file);
                is = there.is(KnownFile(dir / part.ours));
                if (there.numbers.known)
                    oneName[spelled[i]] = is;
            }
        }
        if (is)
            own.push_back(part);
    }
    return own;
}

// ** AN EXISTING OUTPUT IS KEPT UNTIL THE NEW ONE IS COMPLETE. ** Some refusals can only come during the mux: a
// cut past the end of the sources, a split that runs out of clip numbers, a disc whose PMT is too long, a track
// that turns out not to be what its line says. An output of the same name had been opened by then, so a refused
// job left an empty image, or a disc folder with an empty clip, where a finished one had been. When the output
// already exists, the new one is written under a temporary name beside it and takes its place only when the job
// has succeeded; a job that fails removes what it wrote and leaves the old output as it was. An output that does
// not exist yet is written in place, as before. A demux into a folder that exists is written into a temporary folder
// inside it: a demux refused at its end (a cut past the end of the sources) had emptied the files of an earlier demux
// of the same sources.
// ** ONE RUN OF AN OUTPUT AT A TIME. ** The temporary names carry the number of the process, and two runs of one output
// at the same time in two containers (each process 1 there) took the same names: the second removed the files of the
// first as left by an earlier run, the first went on into removed files, and the output was broken while both said
// they had succeeded. Two runs of a new output wrote into the same file even with numbers of their own. A run now holds
// a lock of the system on <output>.tsmuxer-lock beside the output while it runs; a second run of that output is
// refused before it writes anything. The system frees the lock when a run ends in any way, killed too, so a run that
// did not end never stops a later one, and what such a run left is surely not that of a run still going. The file
// goes when the run ends, also when a stop ends it at once; one a killed run left is taken on by the next run. Where
// the file cannot be made (a folder that is not there yet, or cannot be written), the run goes on without it, as
// before.
class OutputLock
{
   public:
    OutputLock() = default;
    OutputLock(const OutputLock&) = delete;
    OutputLock& operator=(const OutputLock&) = delete;
    ~OutputLock() { release(); }

    // the lock file of an output beside it: its name and ".tsmuxer-lock", the name cut short at a character to stay
    // within 255 bytes
    static std::filesystem::path besideName(const std::filesystem::path& dir, const std::u8string& name)
    {
        const std::u8string tag = u8".tsmuxer-lock";
        size_t keep = (std::min)(name.size(), static_cast<size_t>(255) - tag.size());
        while (keep > 0 && keep < name.size() && (static_cast<uint8_t>(name[keep]) & 0xC0) == 0x80)
            --keep;  // not inside a UTF-8 sequence
        return dir / std::filesystem::path(name.substr(0, keep) + tag);
    }

    // Takes the lock in the file given for the output shown; throws OutputError when another run holds it. On
    // Windows the name of the lock file is taken in the form its own length asks for (windowsPath): it is longer than
    // the name of the output it lies beside, and can need the long form where that name does not. A name that is no
    // text (half a pair of UTF-16 units in the name of a folder above the output) cannot be judged that way: it is
    // used as it is, and shown with a mark in place of what is no text.
    void take(const std::filesystem::path& given, const std::string& shown)
    {
        if (!m_path.empty())
            return;
#ifdef _WIN32
        std::filesystem::path lockFile = given;
        if (const std::string text = toUtf8(given.c_str()); given.native() == toWide(text).data())
            lockFile = std::filesystem::path(toWide(windowsPath(text)).data());
#else
        const std::filesystem::path& lockFile = given;
#endif
        for (int attempt = 0; attempt < 5; ++attempt)
        {
            switch (tryOnce(lockFile))
            {
            case Got:
                m_path = lockFile;
                for (auto& slot : s_held)
                    if (const std::filesystem::path::value_type* none = nullptr;
                        slot.compare_exchange_strong(none, m_path.c_str()))
                    {
                        m_listed = true;
                        break;
                    }
                return;
            case Held:
            {
#ifdef _WIN32
                const std::string held = toUtf8(lockFile.c_str());
#else
                const std::u8string u = lockFile.u8string();
                const std::string held(u.begin(), u.end());
#endif
                throw OutputError("Another run writes " + shown + " now: it holds " + held +
                                  ". Run this job again when that run has ended, or give another output. Nothing "
                                  "was written.");
            }
            case Replaced:
                // the run that held it ended and removed it, or it cannot be opened yet: again, with the file of that
                // name now; after the last try the run goes on without a lock
                continue;
            case NoLock:
                return;
            }
        }
    }

    // A stop that ends the program at once (onStopSignal, onConsoleEvent) runs no destructor: the lock files held
    // are removed there, by what a signal handler may call
    static void removeHeld()
    {
        for (auto& slot : s_held)
            if (const auto* name = slot.exchange(nullptr))
#ifdef _WIN32
                DeleteFileW(name);
#else
                unlink(name);
#endif
    }

    [[nodiscard]] bool held() const { return !m_path.empty(); }

   private:
    using Name = std::atomic<const std::filesystem::path::value_type*>;
    static_assert(Name::is_always_lock_free);
    static inline Name s_held[64] = {};
    bool m_listed = false;
    // Takes the file off the list; false when a stop has taken it off to remove it, and the program is ending
    bool unhold()
    {
        if (!m_listed)
            return true;
        m_listed = false;
        for (auto& slot : s_held)
            if (const std::filesystem::path::value_type* mine = m_path.c_str();
                slot.compare_exchange_strong(mine, nullptr))
                return true;
        return false;
    }
    // a stop on another thread (the console window closed) removes the file and ends the program: the name it
    // removes stays as it is until then
    static void waitForTheEnd()
    {
        for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    enum Outcome
    {
        Got,
        Held,
        Replaced,
        NoLock
    };
    std::filesystem::path m_path;
#ifdef _WIN32
    HANDLE m_handle = INVALID_HANDLE_VALUE;
    static bool sameFile(const HANDLE h, const std::filesystem::path& p)
    {
        const HANDLE now = CreateFileW(p.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (now == INVALID_HANDLE_VALUE)
            return false;
        BY_HANDLE_FILE_INFORMATION a{}, b{};
        const bool same = GetFileInformationByHandle(h, &a) && GetFileInformationByHandle(now, &b) &&
                          a.dwVolumeSerialNumber == b.dwVolumeSerialNumber && a.nFileIndexHigh == b.nFileIndexHigh &&
                          a.nFileIndexLow == b.nFileIndexLow;
        CloseHandle(now);
        return same;
    }
    Outcome tryOnce(const std::filesystem::path& p)
    {
        const HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                     nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
        {
            // a file the run that held it has just removed is there until its last handle closes, and cannot be
            // opened: again in a moment (take)
            if (GetLastError() == ERROR_ACCESS_DENIED)
            {
                Sleep(20);
                return Replaced;
            }
            return NoLock;
        }
        OVERLAPPED ov{};
        if (!LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov))
        {
            const DWORD err = GetLastError();
            CloseHandle(h);
            return err == ERROR_LOCK_VIOLATION ? Held : NoLock;
        }
        if (!sameFile(h, p))
        {
            CloseHandle(h);
            return Replaced;
        }
        m_handle = h;
        return Got;
    }
    void release()
    {
        if (m_handle == INVALID_HANDLE_VALUE)
            return;
        if (!unhold())
            waitForTheEnd();
        DeleteFileW(m_path.c_str());  // removed while held: a run that opens it now finds it replaced (tryOnce)
        CloseHandle(m_handle);
        m_handle = INVALID_HANDLE_VALUE;
        m_path.clear();
    }
#else
    int m_fd = -1;
    Outcome tryOnce(const std::filesystem::path& p)
    {
        // for writing, as an exclusive lock over NFS needs; only for reading where another user's file allows no more
        int fd = open(p.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0666);
        if (fd < 0 && errno == EACCES)
            fd = open(p.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0)
            return NoLock;
        if (flock(fd, LOCK_EX | LOCK_NB) != 0)
        {
            const int err = errno;
            close(fd);
            return err == EWOULDBLOCK ? Held : NoLock;
        }
        struct stat held = {};
        struct stat named = {};
        if (fstat(fd, &held) != 0 || stat(p.c_str(), &named) != 0 || held.st_dev != named.st_dev ||
            held.st_ino != named.st_ino)
        {
            close(fd);
            return Replaced;
        }
        m_fd = fd;
        return Got;
    }
    void release()
    {
        if (m_fd < 0)
            return;
        if (!unhold())
            waitForTheEnd();
        unlink(m_path.c_str());  // removed while held: a run that opens it now finds it replaced (tryOnce)
        close(m_fd);
        m_fd = -1;
        m_path.clear();
    }
#endif
};

// ** THE FILE OF A LINK, ALSO WHERE THE WHOLE PATH CANNOT BE WORKED OUT. ** The file an output's symbolic link names
// was asked of the system as a whole path, which it cannot give where a folder above the output may not be read (a job
// started in a folder it could no longer reach by its path). No file was found then: a job over a file that was there
// replaced the link with a plain file and left the file with the old output. There the link is followed by the name
// it holds, through a link of a link too, and the file it ends at is taken where the system says that it is the file
// the link opens. Empty, with ec set, where there is none.
static std::filesystem::path fileOfLink(const std::filesystem::path& link, std::error_code& ec)
{
    std::filesystem::path file = std::filesystem::canonical(link, ec);
    if (!ec)
    {
        // a whole path can be worked out without the link being opened: it is taken only where the system opens
        // that file through the link
        if (std::filesystem::equivalent(link, file, ec) && !ec)
            return file;
        if (!ec)
            ec = std::make_error_code(std::errc::no_such_file_or_directory);
        return {};
    }
    file = link;
    for (int links = 0; links < 40; ++links)
    {
        if (!std::filesystem::is_symlink(std::filesystem::symlink_status(file, ec)))
            break;
        const std::filesystem::path to = std::filesystem::read_symlink(file, ec);
        if (ec)
            return {};
        file = to.is_absolute() ? to : file.parent_path() / to;
    }
    // a ring of links, nothing where the name ends, or another file than the one the link opens
    if (std::filesystem::is_symlink(std::filesystem::symlink_status(file, ec)) || ec ||
        !std::filesystem::equivalent(link, file, ec) || ec)
    {
        if (!ec)
            ec = std::make_error_code(std::errc::no_such_file_or_directory);
        return {};
    }
    return file;
}

// ** AN OUTPUT THE JOB MADE GOES WHEN THE JOB FAILS. ** An output that did not exist was written in place and left as
// far as the job had come: a meta line with the wrong codec, a track a WebM file cannot hold or a mux that stopped
// before its sources were read left a file, a disc folder or a demux folder that looked like a result. Only what this
// job made goes: the file and its split parts, the BDMV and CERTIFICATE folders of a disc folder, the files of a demux
// folder, and the folders made for them; a folder that was there before is never removed, nor anything in it the
// job did not write. One line says so. A source that is cut off is one exception: the job ends with an error that
// says the output holds what the file has, and a new output is kept then (keepNewOutput), as that message says. A job
// that read its sources through but for a read the system refused (checkReads) is the other: what it wrote is kept.
// ** A JOB WITH ITS OWN NUMBERS ADDS TO A DISC FOLDER. ** --mplsOffset and --m2tsOffset are there to put a title beside
// the others of a disc, one run for each title. Replacing the BDMV folder removed the titles of the runs before. With
// either option the new files join the folder. The files a run writes for every title (index.bdmv, MovieObject.bdmv)
// replace those there with ones that keep the folder's titles and add the new one (writeBluRayFiles). A playlist or
// clip number that is taken is refused, not replaced; the blank playlist is the same one for each run. The job is still
// written beside the folder first, so a failed one adds nothing.
class KeepOldOutput
{
   public:
    KeepOldOutput() = default;
    KeepOldOutput(const KeepOldOutput&) = delete;
    KeepOldOutput& operator=(const KeepOldOutput&) = delete;
    ~KeepOldOutput()
    {
        setShownOutputName({}, {});
        if (!m_committed)
            removeFreshOutput();
        if (!m_armed || m_committed || m_swapBegun)
            return;
        std::error_code ec;
        if (m_folder || m_demux)
            std::filesystem::remove_all(m_tmp, ec);  // a folder named by this run's process: whole, by its name
        else if (!m_keepWritten)
            for (const auto& p : ownFiles()) removeFile(p);
        // ** A FAILED JOB SAYS THAT THE OUTPUT THERE STAYS. ** A job that failed over an existing output, on a full
        // drive for one, named only the temporary file it had written, and nothing said that the output of that name
        // was still there as before.
        noteAfterError("The output " + shown(m_givenName) + " is as it was before the job.");
    }

    // A file output (TS, M2TS, ISO, Matroska): returns the name to write. Its split parts are name.split.n.ext; split
    // says the job writes them in place of the file.
    std::string forFile(const std::string& given, const int64_t estimate, const bool split)
    {
        // ** A LINKED OUTPUT IS REPLACED WHERE THE LINK POINTS. ** An output named by a symbolic link to a file was
        // replaced by a plain file holding the new output, and the file the link pointed to kept the old one. The new
        // output is written beside that file and takes its place; the link stays and points to it. A split writes no
        // file of that name, only its parts, which are named and placed by the name as given, beside the link.
        std::string dst = given;
        std::error_code ec;
        std::filesystem::path throughLink;  // the file a link to nothing names: the job writes it through the link
        if (!split && std::filesystem::is_symlink(fsPath(given), ec))
        {
            // An output is written through a link only where the system follows the link to it: else the job ends
            // here, before anything is written (saveSrtLinkRefused).
            if (std::string why; saveSrtLinkRefused(given, why))
                throw OutputError(saveSrtLinkRefusedLine("The output", shown(given), why));
            const std::filesystem::path target = fileOfLink(fsPath(given), ec);
            if (!ec && std::filesystem::is_regular_file(target, ec) &&
                strToLowerCase(pathStr(target.extension())) == strToLowerCase(pathStr(fsPath(given).extension())))
                dst = pathStr(target);
            // The job writes through the link only where the link names nothing. That is so only where the system
            // itself followed the link and found no file (a link it cannot follow gives another error, and nothing
            // is written through it), and where the name the link ends at is not there either. Any other link is
            // held beside itself, and nothing is removed through it.
            else if (std::filesystem::status(fsPath(given), ec).type() == std::filesystem::file_type::not_found)
                if (const std::string named = saveSrtWrittenName(given); named != given)
                    if (const std::filesystem::path file = fsPath(named);
                        std::filesystem::symlink_status(file, ec).type() == std::filesystem::file_type::not_found)
                        throughLink = file;
        }
        const std::filesystem::path out = fsPath(dst);
        const std::filesystem::path dir = out.has_parent_path() ? out.parent_path() : std::filesystem::path(".");
        const std::string stem = pathStr(out.stem());
        const std::string ext = pathStr(out.extension());
        // The lock of an output named by a link lies beside the file the link names, there or not: a run that names
        // that file itself, or by another link, is a run of the same output.
        const std::filesystem::path& held = throughLink.empty() ? out : throughLink;
        m_lock.take(OutputLock::besideName(held.has_parent_path() ? held.parent_path() : std::filesystem::path("."),
                                           held.filename().u8string()),
                    shown(given));
        m_dir = dir;
        m_ext = ext;
        m_newPrefix = newPrefix(stem, ext);
        if (strToLowerCase(ext) == ".iso")
            m_imageSideFile = ext.substr(1) + ".layerbreak.txt";
        clearLeftoverFiles();
        // ** A SPLIT PART LEFT BESIDE A LINK TO NOTHING DOES NOT REPLACE THE LINK. ** A name that begins like a split
        // part of the output counted as "the output is there": the job then wrote beside the link and put its file
        // in the place of the link, which became a plain file, and the file the link names was never written. Such
        // a job writes through its link as without that name; the names that were there are not this job's parts,
        // and a failed job leaves them.
        bool exists = std::filesystem::exists(out, ec);
        bool partsThere = false;
        for (const auto& e : std::filesystem::directory_iterator(dir, ec))
            if (startsWithName(pathStr(e.path().filename()), stem + ".split."))
                (throughLink.empty() ? exists : partsThere) = true;
        // (and a part the drive finds by a name of this output in other letters than the system compares alike)
        if (split && !splitPartsIn(dir, out.stem(), out.extension(), ec).empty())
            (throughLink.empty() ? exists : partsThere) = true;
        if (!exists)
        {
            // Neither the file nor a split part of it is there: whatever of them a failed job writes goes again. An
            // image this job makes and does not finish holds no disc: it goes also when a source is cut off.
            m_freshFile = out;
            m_freshWasLink = std::filesystem::is_symlink(out, ec);
            m_freshLinkFile = throughLink;
            m_freshPartsWereThere = partsThere;
            m_freshSplit = split;
            m_freshName = dst;
            m_freshDir = dir;
            m_freshStem = out.stem();
            m_freshExt = ext;
            m_freshIsImage = strToLowerCase(ext) == ".iso";
            m_createdDirs = missingFolders(dir);
            return dst;
        }
        m_oldPrefix = stem + ".";
        refuseHeldOutput(out, stem, ext, given, split);
        m_givenName = given;
        m_armed = true;
        warnRoom(dir, estimate);
        // the messages name stem.ext and stem.split.n.ext, as the user gave them
        const std::string written = pathStr(dir / u8path(m_newPrefix.substr(0, m_newPrefix.size() - 1)));
        const std::string givenExt = pathStr(fsPath(given).extension());
        setShownOutputName(written, strEndWith(given, givenExt) ? given.substr(0, given.size() - givenExt.size())
                                                                : pathStr(dir / u8path(stem)));
        if (ext.empty())
            return written;
        return pathStr(dir / u8path(m_newPrefix + ext.substr(1)));
    }

    // What a job with its own numbers adds to a disc folder (see above)
    struct DiscNumbers
    {
        bool given = false;
        int firstPlaylist = 0;
        int firstClip = 0;
        int blank = -1;  // the number of the blank playlist and its clip, -1 for none
    };

    // A Blu-ray or AVCHD folder: the disc is written into a folder beside it, and its BDMV and CERTIFICATE folders
    // replace the old ones, or add to them (DiscNumbers). Anything else in the folder is not touched.
    std::string forDiscFolder(const std::string& dst, const int64_t estimate, const DiscNumbers& numbers)
    {
        const std::filesystem::path out = fsPath(dst);
        std::error_code ec;
        std::filesystem::path base = out;
        if (!base.has_filename())
            base = base.parent_path();
        lockFolder(base, shown(dst));
        const std::string tag = ".tsmuxer-new-" + std::to_string(processId());
        std::filesystem::path beside = base;
        beside += u8path(tag);
        const std::filesystem::path inside = out / u8path(tag);
        for (const auto& left : {beside, inside})  // (see clearLeftoverFiles)
            if (std::filesystem::exists(left, ec))
            {
                putBackOldDisc(left, out, dst);
                removeLeftover(left, true);
            }
        if (!std::filesystem::exists(out / "BDMV", ec) && !std::filesystem::exists(out / "CERTIFICATE", ec))
        {
            m_fresh = out;
            m_freshName = dst;
            m_freshFolderExisted = std::filesystem::exists(out, ec);
            m_createdDirs = missingFolders(out);
            return dst;
        }
        if (numbers.given)
        {
            refuseTakenNumbers(dst, numbers);
            m_addToDisc = true;
            m_blankNumber = numbers.blank;
        }
        m_dir = out;
        m_tmp = discTempFolder(beside, inside);
        m_givenName = dst;
        m_folder = true;
        m_armed = true;
        warnRoom(m_tmp.has_parent_path() ? m_tmp.parent_path() : std::filesystem::path("."), estimate);
        setShownOutputName(pathStr(m_tmp), dst);
        return pathStr(m_tmp);
    }

    // A demux folder: the files are written into a folder inside it, and replace the files of the same names there.
    // Every other file in the folder is not touched.
    std::string forDemuxFolder(const std::string& dst, const int64_t estimate)
    {
        const std::filesystem::path out = fsPath(dst);
        std::error_code ec;
        lockFolder(out.has_filename() ? out : out.parent_path(), shown(dst));
        if (!std::filesystem::is_directory(out, ec))
        {
            // Only a folder this job makes. A file of that name is not a folder of the job's, and was never removed
            // with it: the demux fails on it and it stays.
            if (!std::filesystem::exists(out, ec))
            {
                m_freshDemux = out;
                m_freshName = dst;
                m_createdDirs = missingFolders(out);
            }
            return dst;
        }
        m_dir = out;
        m_tmp = out / u8path(".tsmuxer-new-" + std::to_string(processId()));
        if (std::filesystem::exists(m_tmp, ec))
            removeLeftover(m_tmp, true);  // left by a job of an earlier process with the same number
        m_givenName = dst;
        m_demux = true;
        m_armed = true;
        warnRoom(out, estimate);
        setShownOutputName(pathStr(m_tmp), dst);
        return pathStr(m_tmp);
    }

    // ** A SAVE-SRT FILE IS HELD AS THE OUTPUT IS. ** Its temporary name carries the number of the process too, and two
    // runs at the same time that wrote one .srt in two containers wrote the same temporary file. The file save-srt
    // writes has its own lock beside it, taken before anything is written: a second run that writes that .srt is
    // refused as a second run of its output is.
    // a link the system does not follow to its file is not written through: the job ends here, and a scan says so
    static void refuseSaveSrtLink(const std::string& name)
    {
        if (std::string why; saveSrtLinkRefused(name, why))
            throw OutputError(saveSrtLinkRefusedLine("The save-srt file", shown(name), why));
    }
    // False where the lock file is one this job already holds: to the drive the name is that of another save-srt file.
    bool lockSaveSrt(const std::string& name)
    {
        // one look at the link: whether it is written through, and where the file is written
        bool refused = false;
        std::string why;
        const std::string place = saveSrtFixPlace(name, refused, why);
        if (refused)
            throw OutputError(saveSrtLinkRefusedLine("The save-srt file", shown(name), why));
        const std::filesystem::path p = fsPath(place);
        const std::filesystem::path dir = p.has_parent_path() ? p.parent_path() : std::filesystem::path(".");
        const std::filesystem::path lock = OutputLock::besideName(dir, p.filename().u8string());
        for (const std::filesystem::path& other : m_srtLockNames)
            if (std::error_code ec; std::filesystem::equivalent(lock, other, ec) && !ec)
                return false;
        m_srtLockNames.push_back(lock);
        m_srtLocks.push_back(std::make_unique<OutputLock>());
        m_srtLocks.back()->take(lock, shown(name));
        return true;
    }

    // The job ends with an error over a source that is cut off, and that error says the output holds what the file
    // has: a new file or disc folder is kept, as before. An image still goes, and an old output stays as it was.
    // image: an .iso as well, which is complete as an image by then
    void keepNewOutput(const bool image = false)
    {
        m_keepNew = true;
        m_keepImage = image;
    }

    // The new output stays under its temporary name, beside the old one, which stays as it was: an image refused as
    // too big for its disc, whose refusal names it
    void keepWritten() { m_keepWritten = true; }

    // The output is written under a temporary name, as one of that name exists
    [[nodiscard]] bool armed() const { return m_armed; }

    // The disc folder a job with its own numbers adds its title to (DiscNumbers), whose index.bdmv and
    // MovieObject.bdmv keep their titles; empty for any other output
    [[nodiscard]] std::string addsTitleTo() const { return m_folder && m_addToDisc ? pathStr(m_dir) : std::string(); }

    // A folder a job makes beside its output under a name with the number of the process (the disc of --inner-only
    // before its image is laid out). One of that name was left by an earlier run of the same number: one that did not
    // end, or one whose image did not fit the disc, which kept it as a whole disc and said so. It goes first, and is
    // said, as in clearLeftoverFiles; one that cannot be removed refuses the job, as it would be written into.
    static void clearLeftoverFolder(const std::filesystem::path& p)
    {
        std::error_code ec;
        if (!std::filesystem::exists(std::filesystem::symlink_status(p, ec)))
            return;
        std::filesystem::remove_all(p, ec);
        std::error_code there;
        if (ec || std::filesystem::exists(std::filesystem::symlink_status(p, there)))
            throw OutputError(pathStr(p) + ", left by an earlier run of this output, cannot be removed: " +
                              (ec ? reason(ec) : std::string("it is still there")) +
                              ". Remove it, and run the job again. Nothing was written.");
        LTRACE(LT_INFO, 2, "Removed " << pathStr(p) << ", left by an earlier run of this output.");
    }

    // The playlist and clip numbers a job with its own numbers begins with are free in the disc folder dst. A scan
    // writes under a name of its own, and asks this of the output as given: it said "Scan: no warnings." where the
    // mux refused the numbers.
    static void refuseTakenNumbers(const std::string& dst, const DiscNumbers& numbers)
    {
        if (!numbers.given)
            return;
        const std::filesystem::path out = fsPath(dst);
        refuseTaken(out, "PLAYLIST", numbers.firstPlaylist, "playlist", "--mplsOffset", dst);
        refuseTaken(out, "STREAM", numbers.firstClip, "clip", "--m2tsOffset", dst);
    }

    // The job has succeeded: the new output takes the old one's place. When that fails, the new output is left where
    // the message says it is: it used to be removed as the job ended, after the message had named it as complete.
    void commit()
    {
        if (!m_armed || m_committed)
        {
            m_committed = true;
            return;
        }
        // Only the first numbers can be seen before the mux: a job of several clips can run into a later one. Refused
        // before anything has moved, so the folder stays as it was.
        if (m_folder && m_addToDisc)
            refuseWrittenNumbers();
        m_swapBegun = true;
        std::error_code ec;
        if (m_demux)
        {
            std::vector<std::filesystem::path> files;
            for (const auto& e : std::filesystem::directory_iterator(m_tmp, ec)) files.push_back(e.path());
            if (ec)
                throw OutputError("The new demux is complete in " + pathStr(m_tmp) +
                                  ", but its files could not be moved into " + pathStr(m_dir) + ": " + ec.message());
            for (const auto& p : files)
            {
                const std::filesystem::path to = m_dir / p.filename();
                std::filesystem::rename(p, to, ec);
                if (ec)
                    throw OutputError("The new demux is complete in " + pathStr(m_tmp) + ", but " +
                                      pathStr(p.filename()) + " could not replace " + pathStr(to) + ": " +
                                      ec.message());
            }
            std::filesystem::remove_all(m_tmp, ec);
        }
        else if (m_folder && m_addToDisc)
            moveTitleIn();
        else if (m_folder)
            moveDiscIn();
        else
        {
            // An image with no layer break pads has no layer break map of its own: the map of the old image stayed
            // beside it, and described a disc that was no longer there. It goes once the new image is in place.
            const bool newSideFile =
                !m_imageSideFile.empty() && std::filesystem::exists(m_dir / u8path(m_newPrefix + m_imageSideFile), ec);
            std::vector<std::string> written;
            bool split = false;
            for (const auto& p : ownFiles())
            {
                const std::string name = pathStr(p.filename());
                written.push_back(m_oldPrefix + name.substr(m_newPrefix.size()));
                split = split || isSplitPart(written.back());
                const std::filesystem::path to = m_dir / u8path(written.back());
                std::filesystem::rename(p, to, ec);
                if (ec)
                    throw OutputError("The new output is complete as " + pathStr(p) + ", but it could not replace " +
                                      pathStr(to) + ": " + ec.message());
            }
            if (!m_imageSideFile.empty() && !newSideFile)
                std::filesystem::remove(m_dir / u8path(m_oldPrefix + m_imageSideFile), ec);
            // A split job over the parts of an earlier one replaced parts 1 to n, and parts n+1 and on stayed beside
            // them without a word: the folder held one set of parts made by two jobs. Those parts go, and only parts
            // named as this job names its own (name.split.<number>.ext).
            if (split)
                removeStaleParts(written);
        }
        m_committed = true;
    }

   private:
    // A name of up to 255 bytes, as a file name may have, made a temporary name longer than that: it could not be
    // created, and an existing output of such a name could no longer be replaced. The stem is cut short in the
    // temporary name, at a character, so that it, its split parts (".split.<n>") and the layer break map of an image
    // stay within 255 bytes.
    static std::string newPrefix(const std::string& stem, const std::string& ext)
    {
        const std::string tag = ".tsmuxer-new-" + std::to_string(processId()) + ".";
        const size_t longest = tag.size() + std::string("split.99999.layerbreak.txt").size() + ext.size();
        size_t keep = longest < 255 ? (std::min)(stem.size(), 255 - longest) : 0;
        while (keep > 0 && keep < stem.size() && (static_cast<uint8_t>(stem[keep]) & 0xC0) == 0x80)
            --keep;  // not inside a UTF-8 sequence
        return stem.substr(0, keep) + tag;
    }

    // A name of the forms this job writes under its temporary prefix: the output, its split parts and the layer break
    // map of an image. Any other name that begins so is not the job's, and was committed and removed with it.
    [[nodiscard]] bool isOwnName(const std::string& name) const
    {
        const std::string main =
            m_ext.empty() ? m_newPrefix.substr(0, m_newPrefix.size() - 1) : m_newPrefix + m_ext.substr(1);
        const auto same = [](const std::string& a, const std::string& b)
        { return a.size() == b.size() && startsWithName(a, b); };
        return same(name, main) || isPartOf(name, m_newPrefix + "split.", m_ext) ||
               (!m_imageSideFile.empty() && same(name, m_newPrefix + m_imageSideFile));
    }

    // ** WHAT AN EARLIER RUN OF THE SAME NUMBER LEFT GOES FIRST. ** The temporary names carry the number of the
    // process, and a run that was ended hard (a container killed, the machine going down) left its files under them. A
    // later run of the same number, as every run in a container has, took them for its own: a split of parts from two
    // jobs, a disc with clips that no playlist plays, a title nobody asked for. The names of the forms this job writes
    // are removed before it writes, and each is said; one that cannot be removed refuses the job, as it would be taken
    // in.
    void clearLeftoverFiles() const
    {
        std::vector<std::filesystem::path> left;
        std::error_code ec;
        for (const auto& e : std::filesystem::directory_iterator(m_dir, ec))
            if (isOwnName(pathStr(e.path().filename())))
                left.push_back(e.path());
        std::sort(left.begin(), left.end());
        for (const auto& p : left) removeLeftover(p, false);
    }
    // ** THE OLD DISC IN A LEFTOVER IS NOT REMOVED. ** A run ended hard while its new disc took the old one's place
    // (the machine going down, a container killed) leaves the old disc in its temporary folder, in old. Where the disc
    // folder has no BDMV, the old one is put back first, and said. Where it has one, the new disc came in: the old one
    // is the user's earlier disc (or the files a title added to it replaced), and the job is refused, so that it is not
    // removed with the leftover.
    static void putBackOldDisc(const std::filesystem::path& left, const std::filesystem::path& out,
                               const std::string& dst)
    {
        const std::filesystem::path old = left / "old";
        std::error_code ec;
        if (!std::filesystem::exists(old, ec))
            return;
        const bool noDisc = !std::filesystem::exists(out / "BDMV", ec);  // as the run left it, before anything is back
        for (const char* sub : {"BDMV", "CERTIFICATE"})
            if (std::error_code there;
                noDisc && std::filesystem::exists(old / sub, there) && !std::filesystem::exists(out / sub, there))
            {
                std::filesystem::rename(old / sub, out / sub, ec);
                if (ec)
                    throw OutputError("The disc that was in " + shown(dst) + " is in " + pathStr(old) +
                                      ", left by an earlier " +
                                      "run of this output that did not end, and could not be put back: " + reason(ec) +
                                      ". Move it back, and run the job again. Nothing was written.");
                LTRACE(LT_INFO, 2,
                       "Put back " << pathStr(out / sub) << " from " << pathStr(old)
                                   << ", where an earlier run of this output that did not end had moved it.");
            }
        for (const char* sub : {"BDMV", "CERTIFICATE"})
            if (std::filesystem::exists(old / sub, ec))
                throw OutputError(pathStr(left) +
                                  ", left by an earlier run of this output that did not end, holds the " +
                                  "files that were in " + shown(dst) + " before that run, in " + pathStr(old) +
                                  ". Move it away or remove it, and run the job again. Nothing was written.");
    }
    // the system's reason, without the full stop some systems end it with
    static std::string reason(const std::error_code& ec)
    {
        std::string text = ec.message();
        while (!text.empty() &&
               (text.back() == '.' || text.back() == ' ' || text.back() == '\r' || text.back() == '\n'))
            text.pop_back();
        return text;
    }
    static void removeLeftover(const std::filesystem::path& p, const bool folder)
    {
        std::error_code ec;
        if (folder)
            std::filesystem::remove_all(p, ec);
        else
            std::filesystem::remove(p, ec);
        std::error_code there;
        if (ec || std::filesystem::exists(p, there))
            throw OutputError(pathStr(p) + ", left by an earlier run of this output that did not end, cannot be " +
                              "removed: " + (ec ? reason(ec) : std::string("it is still there")) +
                              ". Remove it, and run the job again. Nothing was written.");
        LTRACE(LT_INFO, 2, "Removed " << pathStr(p) << ", left by an earlier run of this output that did not end.");
    }

    // ** AN OUTPUT HELD OPEN IS REFUSED BEFORE THE JOB. ** On Windows a file that another program holds open cannot be
    // replaced: the new output was written whole beside it and then could not take its place, an image of --bdmv-to-iso
    // after the whole copy, a mux after the whole mux. The output and its split parts are opened alone first, as the
    // replacing needs them; one that another program holds refuses the job at once.
    void refuseHeldOutput([[maybe_unused]] const std::filesystem::path& out, [[maybe_unused]] const std::string& stem,
                          [[maybe_unused]] const std::string& ext, [[maybe_unused]] const std::string& given,
                          [[maybe_unused]] const bool split) const
    {
#ifdef _WIN32
        std::vector<std::filesystem::path> files;
        std::error_code ec;
        if (std::filesystem::is_regular_file(out, ec))
            files.push_back(out);
        if (split)
            for (const SplitPart& part : splitPartsIn(m_dir, u8path(stem), u8path(ext), ec))
                if (std::error_code type; std::filesystem::is_regular_file(part.file, type))
                    files.push_back(part.file);
        for (const auto& p : files)
        {
            const HANDLE h = CreateFileW(p.c_str(), DELETE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE)
                CloseHandle(h);
            else if (GetLastError() == ERROR_SHARING_VIOLATION)
                throw OutputError((p == out ? shown(given) : pathStr(p)) +
                                  " is open in another program, and the new output could not take its place. Close "
                                  "it there and run the job again. Nothing was written.");
        }
#endif
    }

    // ** A DISC FOLDER BEHIND A LINK OR A MOUNT POINT IS REPLACED TOO. ** The new disc is written into a folder beside
    // the disc folder and renamed into it at the end. Behind a symbolic link, a junction, a mount point or a bind mount
    // (a container's volume) the rename crosses to another file system and is refused, and the job failed at its end.
    // Whether it can be renamed is tried with the empty folder first: when it cannot, the disc is written into a folder
    // inside the disc folder, from where it can. Also when the folder beside cannot be made, at the top of a drive.
    static std::filesystem::path discTempFolder(const std::filesystem::path& beside,
                                                const std::filesystem::path& inside)
    {
        std::error_code ec;
        if (std::filesystem::create_directory(beside, ec) && !ec)
        {
            std::filesystem::rename(beside, inside, ec);
            if (!ec)
            {
                std::filesystem::rename(inside, beside, ec);
                return ec ? inside : beside;
            }
            std::filesystem::remove(beside, ec);
        }
        return inside;
    }

    // ** THE OLD DISC GOES ASIDE FIRST, AND IS REMOVED LAST. ** The old BDMV and CERTIFICATE folders were removed
    // before the new ones were renamed into the disc folder. Where that rename failed, neither disc was left; on
    // Windows a file held open in the old disc stopped the removal half way, and a stop in that time left no disc
    // either. The old folders are now renamed aside into the temporary folder, the new ones renamed in, and the old
    // ones removed when the new disc is in place. A rename that is refused puts back what had moved: the old disc stays
    // as it was, and the new one is complete in the temporary folder, as the message says.
    void moveDiscIn() const
    {
        const std::filesystem::path aside = m_tmp / "old";
        const char* const subs[] = {"BDMV", "CERTIFICATE"};
        std::vector<const char*> movedAside, movedIn;
        std::error_code ec;
        const auto putBack = [&]
        {
            std::error_code back;
            for (auto it = movedIn.rbegin(); it != movedIn.rend() && !back; ++it)
                std::filesystem::rename(m_dir / *it, m_tmp / *it, back);
            for (auto it = movedAside.rbegin(); it != movedAside.rend() && !back; ++it)
                std::filesystem::rename(aside / *it, m_dir / *it, back);
            if (!back)
                std::filesystem::remove(aside, back);
            return !back;
        };
        const auto fail = [&](const std::string& what, const std::string& why)
        {
            if (putBack())
                throw OutputError("The new disc is complete in " + pathStr(m_tmp) + ", but " + what + ": " + why +
                                  ". The old disc in " + pathStr(m_dir) + " is as it was.");
            throw OutputError(
                "The new disc could not take the place of the old one in " + pathStr(m_dir) + ": " + what + ": " + why +
                ". What had moved could not be put back either: of the old disc, what is " + "not in " +
                pathStr(m_dir) + " is in " + pathStr(aside) + ", and of the new one in " + pathStr(m_tmp) + ".");
        };
        std::filesystem::create_directory(aside, ec);
        if (ec)
            fail("the old disc could not be moved aside", reason(ec));
        for (const char* sub : subs)
            if (std::error_code there; std::filesystem::exists(m_dir / sub, there))
            {
                std::filesystem::rename(m_dir / sub, aside / sub, ec);
                if (ec)
                    fail(std::string("the old ") + sub + " folder of " + pathStr(m_dir) + " could not be moved aside",
                         reason(ec));
                movedAside.push_back(sub);
            }
        for (const char* sub : subs)
            if (std::error_code there; std::filesystem::exists(m_tmp / sub, there))
            {
                std::filesystem::rename(m_tmp / sub, m_dir / sub, ec);
                if (ec)
                    fail(std::string("its ") + sub + " folder could not be moved into " + pathStr(m_dir), reason(ec));
                movedIn.push_back(sub);
            }
        std::filesystem::remove_all(m_tmp, ec);
        if (std::error_code there; std::filesystem::exists(m_tmp, there))
            LTRACE(LT_WARN, 2,
                   "Warning: the new disc is in place, but the old one could not be removed from "
                       << pathStr(aside) << (ec ? ": " + reason(ec) : std::string()) << ".");
    }

    // ** A TITLE IS ADDED WHOLE OR NOT AT ALL. ** Its files were renamed into the disc folder one by one, over the
    // files every run writes (index.bdmv, MovieObject.bdmv and their copies): a rename refused half way, on Windows by
    // a file another program holds, left part of the new title in the folder and the old files gone. As for a disc
    // (moveDiscIn), the files it replaces are renamed aside into the temporary folder first, the new ones renamed in,
    // and the old ones removed last; a rename that is refused puts back what had moved.
    void moveTitleIn() const
    {
        const std::filesystem::path aside = m_tmp / "old";
        std::vector<std::filesystem::path> files;  // relative to m_tmp
        std::error_code ec;
        std::vector<std::filesystem::path> folders;  // the empty folders of a disc are written too
        for (auto it = std::filesystem::recursive_directory_iterator(m_tmp, ec);
             !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
            if (it->is_directory(ec))
                folders.push_back(it->path().lexically_relative(m_tmp));
            else if (it->is_regular_file(ec))
                files.push_back(it->path().lexically_relative(m_tmp));
        if (ec)
            throw OutputError("The new title is complete in " + pathStr(m_tmp) + ", but it could not be read: " +
                              reason(ec) + ". The disc folder " + pathStr(m_dir) + " is as it was.");
        std::vector<std::filesystem::path> movedAside, movedIn, madeFolders;
        const auto putBack = [&]
        {
            std::error_code back;
            for (auto it = movedIn.rbegin(); it != movedIn.rend() && !back; ++it)
                std::filesystem::rename(m_dir / *it, m_tmp / *it, back);
            for (auto it = movedAside.rbegin(); it != movedAside.rend() && !back; ++it)
                std::filesystem::rename(aside / *it, m_dir / *it, back);
            for (auto it = madeFolders.rbegin(); it != madeFolders.rend() && !back; ++it)
                std::filesystem::remove(*it, back);
            if (!back)
                std::filesystem::remove_all(aside, back);
            return !back;
        };
        const auto fail = [&](const std::filesystem::path& to, const std::string& why)
        {
            if (putBack())
                throw OutputError("The new title is complete in " + pathStr(m_tmp) + ", but " + pathStr(to) +
                                  " could not be written: " + why + ". The disc folder " + pathStr(m_dir) +
                                  " is as it was.");
            throw OutputError("The new title could not be added to " + pathStr(m_dir) + ": " + pathStr(to) +
                              " could not be written: " + why + ". What had moved could not be put back either: of " +
                              "the files it replaces, what is not in " + pathStr(m_dir) + " is in " + pathStr(aside) +
                              ", and of the new title in " + pathStr(m_tmp) + ".");
        };
        for (const auto& rel : files)
            if (std::error_code there; std::filesystem::exists(m_dir / rel, there))
            {
                std::filesystem::create_directories((aside / rel).parent_path(), ec);
                if (!ec)
                    std::filesystem::rename(m_dir / rel, aside / rel, ec);
                if (ec)
                    fail(m_dir / rel, reason(ec));
                movedAside.push_back(rel);
            }
        for (const auto& rel : folders)
        {
            const std::vector<std::filesystem::path> missing = missingFolders(m_dir / rel);  // deepest first
            for (auto dir = missing.rbegin(); dir != missing.rend(); ++dir)
            {
                std::filesystem::create_directory(*dir, ec);
                if (ec)
                    fail(*dir, reason(ec));
                madeFolders.push_back(*dir);
            }
        }
        for (const auto& rel : files)
        {
            const std::filesystem::path to = m_dir / rel;
            const std::vector<std::filesystem::path> missing = missingFolders(to.parent_path());  // deepest first
            for (auto dir = missing.rbegin(); dir != missing.rend(); ++dir)
            {
                std::filesystem::create_directory(*dir, ec);
                if (ec)
                    fail(to, reason(ec));
                madeFolders.push_back(*dir);
            }
            std::filesystem::rename(m_tmp / rel, to, ec);
            if (ec)
                fail(to, reason(ec));
            movedIn.push_back(rel);
        }
        std::filesystem::remove_all(m_tmp, ec);
        if (std::error_code there; std::filesystem::exists(m_tmp, there))
            LTRACE(LT_WARN, 2,
                   "Warning: the new title is in place, but the files it replaced could not be removed from "
                       << pathStr(aside) << (ec ? ": " + reason(ec) : std::string()) << ".");
    }

    // A file of this number in BDMV/<sub>, of whatever extension: Blu-ray and AVCHD name them differently
    static bool hasNumber(const std::filesystem::path& disc, const char* sub, const int number)
    {
        const std::string name = strPadLeft(int32ToStr(number), 5, '0');
        std::error_code ec;
        for (const auto& e : std::filesystem::directory_iterator(disc / "BDMV" / sub, ec))
            if (pathStr(e.path().stem()) == name)
                return true;
        return false;
    }
    static void refuseTaken(const std::filesystem::path& disc, const char* sub, const int number, const char* what,
                            const char* option, const std::string& dst)
    {
        if (hasNumber(disc, sub, number))
            THROW(ERR_OUTPUT, "The disc folder " << dst << " has " << what << " "
                                                 << strPadLeft(int32ToStr(number), 5, '0') << " already, and " << option
                                                 << " adds to a folder. Give a number that is free, or another folder. "
                                                    "Nothing was written.")
    }
    void refuseWrittenNumbers() const
    {
        std::error_code ec;
        for (const char* sub : {"PLAYLIST", "CLIPINF", "STREAM"})
            for (const auto& e : std::filesystem::directory_iterator(m_tmp / "BDMV" / sub, ec))
            {
                const std::string stem = pathStr(e.path().stem());
                const bool isBlank = m_blankNumber >= 0 && stem == strPadLeft(int32ToStr(m_blankNumber), 5, '0');
                if (!e.is_directory(ec) && !isBlank &&
                    std::filesystem::exists(m_dir / "BDMV" / sub / e.path().filename(), ec))
                    THROW(ERR_OUTPUT, "This job writes " << pathStr(e.path().filename()) << ", and the disc folder "
                                                         << pathStr(m_dir) << " has that file already. Nothing was "
                                                         << "added: give numbers that are free with --mplsOffset and "
                                                         << "--m2tsOffset.")
            }
    }
    static std::filesystem::path u8path(const std::string& s) { return {std::u8string(s.begin(), s.end())}; }
    // ** ONE FORM OF SEPARATOR IN A NAME. ** On Windows a name given with "/" got the folder separator "\" where the
    // names of the files in it were added: messages said "films/disc\film.iso". The names this class
    // makes and says have the system's own separator.
    static std::string pathStr(const std::filesystem::path& p)
    {
#ifdef _WIN32
        // (toUtf8: a file beside the output can have a name that is no valid UTF-16, and the job goes on)
        return toUtf8(std::filesystem::path(p).make_preferred().c_str());
#else
        const std::u8string u = p.u8string();
        return {u.begin(), u.end()};
#endif
    }
    // a name as given, in a message beside the names this class makes (see pathStr)
    static std::string shown(std::string name)
    {
#ifdef _WIN32
        std::replace(name.begin(), name.end(), '/', '\\');
#endif
        return name;
    }
    static bool startsWithName(const std::string& name, const std::string& prefix)
    {
#ifdef _WIN32
        const std::wstring p = wideName(prefix);
        return sameFileName(wideName(name).substr(0, p.size()), p);
#else
        return strStartWith(name, prefix);
#endif
    }
    // The lock of a folder output (OutputLock): beside it, or inside it at the top of a drive (a network share too),
    // where it is a mount point (a container's volume), whose parent is another file system that other containers do
    // not share, and where no file can be made beside it. The folder is taken as the system finds it, links followed
    // and "." and ".." resolved, so that a folder named with them or by a link has the lock of its own name.
    void lockFolder(const std::filesystem::path& given, const std::string& shownName)
    {
        std::error_code ec;
        std::filesystem::path base = std::filesystem::weakly_canonical(given, ec);
        if (ec || base.empty())
            base = given;
        if (!base.has_filename() && base.has_relative_path())
            base = base.parent_path();
        const std::filesystem::path parent = base.has_parent_path() ? base.parent_path() : std::filesystem::path(".");
        bool inside = !base.has_filename() || base.filename() == "." || base.filename() == "..";
#ifdef _WIN32
        const std::wstring root = base.root_name().native();
        const std::filesystem::path rest = base.relative_path();
        const auto separator = [](const wchar_t c) { return c == L'\\' || c == L'/'; };
        if (root.size() > 2 && separator(root[0]) && separator(root[1]) && std::distance(rest.begin(), rest.end()) == 1)
            inside = true;  // \\server\share, which a network drive is
#else
        struct stat a = {};
        struct stat b = {};
        if (!inside && stat(base.c_str(), &a) == 0 && stat(parent.c_str(), &b) == 0 && a.st_dev != b.st_dev)
            inside = true;
#endif
        if (!inside)
            m_lock.take(OutputLock::besideName(parent, base.filename().u8string()), shownName);
        if (!m_lock.held())
            m_lock.take(base / u8".tsmuxer-lock", shownName);
    }
    static unsigned long processId()
    {
#ifdef _WIN32
        return static_cast<unsigned long>(GetCurrentProcessId());
#else
        return static_cast<unsigned long>(getpid());
#endif
    }
    // name.split.<number>.ext, with the name and extension of this output
    bool isSplitPart(const std::string& name) const { return isPartOf(name, m_oldPrefix + "split.", m_ext); }
    // <prefix><number><ext>: prefix is name.split., ext the output's extension with its dot
    static bool isPartOf(const std::string& name, const std::string& prefix, const std::string& ext)
    {
#ifdef _WIN32
        // in UTF-16: a capital and its small letter can have another number of bytes in UTF-8
        const std::wstring n = wideName(name);
        const std::wstring p = wideName(prefix);
        const std::wstring x = wideName(ext);
        if (n.size() <= p.size() + x.size() || !sameFileName(n.substr(0, p.size()), p) ||
            !sameFileName(n.substr(n.size() - x.size()), x))
            return false;
        const std::wstring digits = n.substr(p.size(), n.size() - p.size() - x.size());
        return std::all_of(digits.begin(), digits.end(), [](const wchar_t c) { return c >= L'0' && c <= L'9'; });
#else
        if (!startsWithName(name, prefix) || name.size() <= prefix.size() + ext.size() ||
            !startsWithName(name.substr(name.size() - ext.size()), ext))
            return false;
        const std::string number = name.substr(prefix.size(), name.size() - prefix.size() - ext.size());
        return std::all_of(number.begin(), number.end(), [](const char c) { return c >= '0' && c <= '9'; });
#endif
    }
    void removeStaleParts(const std::vector<std::string>& written) const
    {
        std::vector<std::filesystem::path> stale;
        std::error_code ec;
        const std::string stem = m_oldPrefix.substr(0, m_oldPrefix.size() - 1);
        for (const SplitPart& part : splitPartsIn(m_dir, u8path(stem), u8path(m_ext), ec))
        {
            const bool ours = std::any_of(written.begin(), written.end(),
                                          [&](const std::string& w) { return u8path(w).native() == part.ours; });
            if (std::error_code type; !ours && std::filesystem::is_regular_file(part.file, type))
                stale.push_back(part.file);
        }
        std::sort(stale.begin(), stale.end());
        for (const auto& p : stale)
        {
            std::filesystem::remove(p, ec);
            if (ec)
                LTRACE(LT_WARN, 2,
                       "Warning: " << pathStr(p) << ", a part of an earlier output that this job did not write, could "
                                   << "not be removed: " << ec.message());
            else
                LTRACE(LT_INFO, 2,
                       "Removed " << pathStr(p) << ", a part of an earlier output that this job did not " << "write.");
        }
    }
    std::vector<std::filesystem::path> ownFiles() const
    {
        std::vector<std::filesystem::path> files;
        std::error_code ec;
        for (const auto& e : std::filesystem::directory_iterator(m_dir, ec))
            if (isOwnName(pathStr(e.path().filename())))
                files.push_back(e.path());
        return files;
    }
    // The folders of p that are not there yet, p first: the job makes them, and a failed job removes those of them
    // that are empty when its output has gone.
    static std::vector<std::filesystem::path> missingFolders(std::filesystem::path p)
    {
        std::vector<std::filesystem::path> dirs;
        std::error_code ec;
        while (!p.empty() && !std::filesystem::exists(p, ec) && !ec)
        {
            dirs.push_back(p);
            if (!p.has_parent_path() || p.parent_path() == p)
                break;
            p = p.parent_path();
        }
        return dirs;
    }

    // Removes the file p, and says whether it had a byte in it. An empty file or folder that goes is not reported:
    // that was the rule for an empty disc skeleton and an empty demux folder before.
    // A file known to be another one stays, and keptOther is set (keepAnotherFile).
    static bool removeFile(const std::filesystem::path& p, bool* keptOther = nullptr)
    {
        std::error_code ec;
        if (keepAnotherFile(p))
        {
            if (keptOther != nullptr)
                *keptOther = true;
            return false;
        }
        const auto size = std::filesystem::file_size(p, ec);
        const bool hadData = !ec && size > 0;
        return removeOwnFile(p, ec) && hadData;
    }

    // A failed job: the output it made in place goes (see above the class). Nothing that was there when the job began
    // is touched: forFile, forDiscFolder and forDemuxFolder name an output here only when it was not there.
    void removeFreshOutput() const
    {
        std::error_code ec;
        bool removedData = false;
        bool keptAny = false;  // a file known to be another one stayed
        if (!m_freshFile.empty())
        {
            if (m_keepNew && (!m_freshIsImage || m_keepImage))
                return;
            // the file and its split parts: none of them was there (forFile). Only names of the form of a part,
            // name.split.<number>.ext: every name that began with name.split. went, also o.split.notes.txt and
            // o.split.1.mkv beside a split to o.ts, written there while the job ran.
            // ** A LINK TO NOTHING STAYS. ** An output named by a symbolic link whose file was not there was written
            // where the link points, through it. A job that failed removed the link, and the file it had written there
            // stayed. That file goes now, and the link stays as it was. It is the file the link named when the job
            // began (forFile), not the one it names now: a link that was pointed to another file while the job ran
            // names a file this job did not write. A split writes nothing through the link, and removes nothing
            // through it. A name that was no link then and is one now is not this job's file either.
            std::vector<std::filesystem::path> files;
            if (const std::filesystem::path& written = m_freshWasLink ? m_freshLinkFile : m_freshFile;
                !written.empty() && !std::filesystem::is_symlink(written, ec) &&
                std::filesystem::is_regular_file(written, ec))
                files.push_back(written);
            if (m_freshSplit && !m_freshPartsWereThere)
                for (const SplitPart& part : splitPartsIn(m_freshDir, m_freshStem, u8path(m_freshExt), ec))
                    if (std::error_code type; std::filesystem::is_regular_file(part.file, type))
                        files.push_back(part.file);
            for (const auto& p : files) removedData = removeFile(p, &keptAny) || removedData;
        }
        else if (!m_fresh.empty())
        {
            if (m_keepNew)
            {
                removeEmptySkeleton();
                return;
            }
            // BDMV and CERTIFICATE were not there (forDiscFolder): the job made them and all that is in them
            for (const char* sub : {"BDMV", "CERTIFICATE"})
            {
                std::vector<std::filesystem::path> files;
                std::vector<std::filesystem::path> dirs;
                for (auto it = std::filesystem::recursive_directory_iterator(m_fresh / sub, ec);
                     !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
                    if (it->is_regular_file(ec))
                        files.push_back(it->path());
                    else if (it->is_directory(ec))
                        dirs.push_back(it->path());
                bool keptOther = false;
                for (const auto& p : files) removedData = removeFile(p, &keptOther) || removedData;
                keptAny = keptAny || keptOther;
                if (!keptOther)
                    std::filesystem::remove_all(m_fresh / sub, ec);  // the folders the job made in them
                else  // a file that is not this job's stays, and so do the folders it is in
                {
                    for (auto d = dirs.rbegin(); d != dirs.rend(); ++d)
                        if (std::filesystem::is_empty(*d, ec) && !ec)
                            std::filesystem::remove(*d, ec);
                    if (std::filesystem::is_empty(m_fresh / sub, ec) && !ec)
                        std::filesystem::remove(m_fresh / sub, ec);
                }
            }
        }
        else if (!m_freshDemux.empty())
        {
            if (m_keepNew)
                return;
            // the folder was not there (forDemuxFolder): the files in it are the job's
            std::vector<std::filesystem::path> files;
            for (const auto& e : std::filesystem::directory_iterator(m_freshDemux, ec))
                if (e.is_regular_file(ec))
                    files.push_back(e.path());
            for (const auto& p : files) removedData = removeFile(p, &keptAny) || removedData;
        }
        else
            return;
        for (const auto& d : m_createdDirs)
            if (std::filesystem::is_directory(d, ec) && std::filesystem::is_empty(d, ec) && !ec)
                std::filesystem::remove(d, ec);
        if (removedData && keptAny)
            noteAfterError("The unfinished output " + m_freshName + " was removed, but for the file named above.");
        else if (removedData)
            noteRemovedOutput(m_freshName);
        // ** AN UNFINISHED OUTPUT THAT CANNOT BE REMOVED IS SAID. ** Written through a symbolic link whose file's
        // name could not be worked out, the unfinished output is not removed (only a file known to be this job's
        // is). It stayed without a word. One line says that it is there.
        else if (m_freshWasLink && m_freshLinkFile.empty() && !m_freshFile.empty() && !m_freshSplit &&
                 std::filesystem::is_regular_file(m_freshFile, ec))
            noteAfterError("The unfinished output behind the symbolic link " + shown(m_freshName) +
                           " was not removed: the name of the file it leads to could not be worked out.");
    }

    // A disc folder written in place whose job failed before any of its files had a byte in it: the BDMV and
    // CERTIFICATE folders made for it, and the folder itself when this job made it, go again. A refusal that can come
    // only during the mux, a program map table longer than 1021 bytes, left an empty disc skeleton. Now used only when
    // the output is kept (keepNewOutput): a disc with data in it stays then.
    void removeEmptySkeleton() const
    {
        std::error_code ec;
        for (const char* sub : {"BDMV", "CERTIFICATE"})
            for (auto it = std::filesystem::recursive_directory_iterator(m_fresh / sub, ec);
                 !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
                if (it->is_regular_file(ec) && it->file_size(ec) > 0)
                    return;
        for (const char* sub : {"BDMV", "CERTIFICATE"}) std::filesystem::remove_all(m_fresh / sub, ec);
        if (!m_freshFolderExisted && std::filesystem::is_empty(m_fresh, ec) && !ec)
            std::filesystem::remove(m_fresh, ec);
    }

    static void warnRoom(const std::filesystem::path& dir, const int64_t estimate) { warnRoomForBoth(dir, estimate); }

    OutputLock m_lock;  // first: ended last
    std::vector<std::unique_ptr<OutputLock>> m_srtLocks;
    std::vector<std::filesystem::path> m_srtLockNames;
    bool m_armed = false;
    bool m_committed = false;
    bool m_swapBegun = false;  // the swap has begun: what the job wrote is not removed any more
    bool m_folder = false;
    std::filesystem::path m_fresh;  // a disc folder written in place (forDiscFolder)
    bool m_addToDisc = false;       // the job's files join the folder (DiscNumbers)
    int m_blankNumber = -1;
    // a demux folder this job makes (forDemuxFolder)
    std::filesystem::path m_freshDemux;
    // a file this job makes (forFile): an ISO image, a transport stream or a Matroska file, and its split parts
    std::filesystem::path m_freshFile;
    bool m_freshWasLink = false;            // that name was a symbolic link when the job began
    std::filesystem::path m_freshLinkFile;  // the file the link named then, where the job writes through it
    bool m_freshPartsWereThere = false;     // names like split parts lay beside such a link: not this job's
    bool m_freshSplit = false;              // a split: nothing is written through a link
    std::filesystem::path m_freshDir;
    std::filesystem::path m_freshStem;  // of the output: its parts are name.split.<number>.ext
    std::string m_freshExt;             // with its dot
    bool m_freshIsImage = false;
    std::string m_freshName;  // the output as the job names it, for the line that says it was removed
    std::vector<std::filesystem::path>
        m_createdDirs;           // the folders the output needs that were not there, deepest first
    bool m_keepNew = false;      // keepNewOutput
    bool m_keepImage = false;    // the same
    bool m_keepWritten = false;  // keepWritten
    bool m_freshFolderExisted = false;
    bool m_demux = false;
    std::filesystem::path m_dir;
    std::filesystem::path m_tmp;
    std::string m_oldPrefix;
    std::string m_ext;  // the output's extension with its dot, as the user gave it
    std::string m_newPrefix;
    std::string m_imageSideFile;  // "iso.layerbreak.txt" when the file is an ISO image, after either prefix
    std::string m_givenName;      // the output as given, when it is there and kept until the new one is complete
};

// ** --bdmv-to-iso KEEPS AN IMAGE THAT IS THERE UNTIL THE NEW ONE IS COMPLETE. ** The image was written in place: the
// old one was gone the moment the new one was begun, and a stop or a full drive left a cut-off image under its name,
// which holds no disc. It is written under a temporary name now and takes the old one's place when it is finished,
// as a mux to an image does (KeepOldOutput). The drive needs room for both while it runs, which is warned about by
// the size of the image. An image refused as too big for the disc is kept, as it was before: under its temporary
// name, which the refusal names, when an image was there, as that one stays.
// ** A STOP WHILE THE IMAGE IS FINISHED REMOVES IT. ** As for a mux (FinishWatch): a request after the copy, while the
// file system was written and the image checked, ended the program at once, and left the image.
static int buildIsoKeepingOld(GuardedIsoOptions& opt)
{
    // ended here, before the caller ends a stopped run by its signal (endBySignal), which does not come back
    KeepOldOutput keepOld;
    opt.outIso = keepOld.forFile(opt.outIso, 0, false);  // the room is said when the image's size is known
    opt.tempName = keepOld.armed();
    opt.beforeSuccess = [&keepOld]
    {
        keepOld.commit();
        markOutputInPlace();
    };
    const FinishWatch finishWatch;
    bool sizeRefused = false;
    const int result = buildGuardedIso(opt, &sizeRefused);
    if (result != 0 && sizeRefused && opt.keepTooBigImage)
    {
        if (keepOld.armed())
            keepOld.keepWritten();
        else
            keepOld.commit();  // no image was there: the one written stays under its name, as it did
    }
    return result;
}

// --inner-only on a direct mux to an ISO image. The image cannot be laid out while the disc is muxed into it: the
// zeros start at the end of the first layer's share of the data, and the size of the data is known only when the mux
// is over (the estimate before it is off both ways). So the disc is muxed into a folder beside the image, and the
// image is then laid out from that folder by the code of the BDMV folder to ISO route, which gives the same image as
// those two steps by hand. The folder goes when the job ends, unless the image was refused for its size: the folder is
// a whole disc then and is kept (keepInnerDisc), so an image can be made from it without muxing again.
struct InnerOnlyFolder
{
    std::filesystem::path path;
    bool keep = false;
    InnerOnlyFolder() = default;
    InnerOnlyFolder(const InnerOnlyFolder&) = delete;
    InnerOnlyFolder& operator=(const InnerOnlyFolder&) = delete;
    ~InnerOnlyFolder()
    {
        std::error_code ec;
        if (!keep && !path.empty())
            std::filesystem::remove_all(path, ec);
    }
    [[nodiscard]] std::string str() const
    {
        const std::u8string u = path.u8string();
        return {u.begin(), u.end()};
    }
};

static unsigned long currentProcessId()
{
#ifdef _WIN32
    return static_cast<unsigned long>(GetCurrentProcessId());
#else
    return static_cast<unsigned long>(getpid());
#endif
}

// ** ONE KEPT DISC FOR EACH OUTPUT. ** The disc of a run whose image did not fit the disc was kept under the name of
// its folder, which carries the number of the process: every such run kept one more whole disc beside the image, and a
// later run of the same number (every run in a container) removed it. It is kept as <name>.tsmuxer-inner now. A later
// run of the output whose image does not fit either puts its own disc there: the disc there is renamed aside, the new
// one moved in, and the old one removed last, which is said. Where the new one cannot be moved in (on Windows a file
// of the old disc open in another program), the old one is put back, and the new one is kept in a folder of its own,
// <name>.tsmuxer-inner-<count>, which the refusal names.
static void keepInnerDisc(InnerOnlyFolder& folder, const std::filesystem::path& kept)
{
    const auto str = [](const std::filesystem::path& p)
    {
        const std::u8string u = p.u8string();
        return std::string(u.begin(), u.end());
    };
    // Where the disc cannot take that place, it is kept under a name of its own that no later run takes for a
    // leftover of its own number (clearLeftoverFolder), which the refusal names
    const auto ownName = [&]
    {
        std::filesystem::path own = kept;
        own += "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        std::error_code moved;
        std::filesystem::rename(folder.path, own, moved);
        if (!moved)
            folder.path = own;
    };
    std::error_code ec;
    const std::filesystem::file_status there = std::filesystem::symlink_status(kept, ec);
    if (!std::filesystem::exists(there))
    {
        std::filesystem::rename(folder.path, kept, ec);
        if (ec)
            ownName();
        else
            folder.path = kept;
        return;
    }
    if (!std::filesystem::is_directory(there))
    {
        ownName();
        return;
    }
    std::filesystem::path aside = kept;
    aside += "-old-" + std::to_string(currentProcessId());
    std::filesystem::remove_all(aside, ec);  // left by a run that ended while it put its disc in place
    std::filesystem::rename(kept, aside, ec);
    if (ec)
    {
        ownName();
        return;
    }
    std::filesystem::rename(folder.path, kept, ec);
    if (ec)
    {
        std::error_code back;
        std::filesystem::rename(aside, kept, back);
        if (back)
            LTRACE(LT_WARN, 2,
                   "Warning: the disc an earlier run of this output kept is in "
                       << str(aside) << ", and could not be put back in " << str(kept) << ": " << back.message());
        ownName();
        return;
    }
    folder.path = kept;
    std::filesystem::remove_all(aside, ec);
    if (std::error_code left; ec || std::filesystem::exists(std::filesystem::symlink_status(aside, left)))
        LTRACE(LT_WARN, 2,
               "Warning: the disc an earlier run of this output kept is in "
                   << str(aside) << ", and could not be removed" << (ec ? ": " + ec.message() : std::string()) << ".");
    else
        LTRACE(LT_INFO, 2,
               "The disc an earlier run of this output kept in "
                   << str(kept) << " was removed: the disc of this run takes its place.");
}

// Whether this job takes the --inner-only route of a direct mux to an ISO image. Refuses, before anything is made, what
// the option cannot do; says so where it is ignored.
static bool innerOnlyIsoAsked(const MuxerManager& muxerManager, const DiskType dt, const std::string& dstFile)
{
    if (!muxerManager.getInnerOnly())
        return false;
    if (dt == DiskType::AVCHD)
        THROW(ERR_USAGE, "--inner-only lays out a Blu-ray disc image, and this is an AVCHD disc. Leave it out.")
    if (dt != DiskType::BLURAY)
    {
        LTRACE(LT_WARN, 2,
               "Warning: --inner-only applies to a Blu-ray disc image (--blu-ray and an .iso output) and is being "
               "ignored.");
        return false;
    }
    if (strToUpperCase(extractFileExt(dstFile)) != "ISO")
    {
        LTRACE(LT_WARN, 2,
               "Warning: --inner-only applies to an .iso destination and is being ignored, because this mux writes a "
               "folder and only a disc image has sector positions. Author the folder as now, then run it through BDMV "
               "folder to ISO with --inner-only, or name the output .iso.");
        return false;
    }
    const int64_t discBytes = muxerManager.getDiscSizeLimit();
    if (discBytes <= 0)
        THROW(ERR_USAGE,
              "--inner-only needs the disc it is for, to know where its layers end: add --disc-size, such as "
              "--disc-size=bd50, or the Free Sectors of your disc with an s behind them (--disc-size=24438784s). "
              "Nothing has been written.")
    std::vector<int> breaks = muxerManager.getLayerBreakLbns();
    if (breaks.empty())
    {
        std::string warning, error;
        breaks = defaultLayerBreaks(discBytes, warning, error);
        if (!error.empty())
            THROW(ERR_USAGE, error << " Nothing has been written.")
    }
    if (breaks.empty())
    {
        LTRACE(LT_INFO, 2,
               "--inner-only: a single layer disc has no layer break and no outer edge to pad: its data already starts "
               "at the centre of the disc. The image is muxed as without --inner-only.");
        return false;
    }
    // A guard given beside --inner-only on the meta line is refused when the line is read (parseMuxOpt).
    return true;
}

// `discMeta` is the title and the pictures the new disc gets.
static void refuseSourceAsOutput(const MuxerManager& muxerManager, const std::string& dstFile,
                                 const DiscMeta& discMeta = {})
{
    std::error_code ec;
    const std::filesystem::path out = fsPath(dstFile);
    const std::vector<std::string> sources = muxerManager.filesRead();
    const auto fileText = [](const std::filesystem::path& p)
    {
#ifdef _WIN32
        return toUtf8(p.c_str());
#else
        const std::u8string u = p.u8string();
        return std::string(u.begin(), u.end());
#endif
    };
    // A split writes name.split.n.ext beside the name it was given, so a source named so is written over as well. A
    // job without a split writes no such name, and was refused all the same.
    if (muxerManager.splitAsked())
    {
        const std::filesystem::path outDir = out.has_parent_path() ? out.parent_path() : std::filesystem::path(".");
        std::vector<SplitPart> parts = splitPartsIn(outDir, out.stem(), out.extension(), ec);
        if (ec)  // a folder that may be written to but not listed: the names of the parts are asked about one by one
            for (int k = 1; k < 1000; ++k)
            {
                std::filesystem::path name = out.stem();
                name += ".split." + std::to_string(k);
                name += out.extension();
                if (std::error_code there; std::filesystem::exists(outDir / name, there))
                    parts.push_back({outDir / name, name.native()});
            }
        std::vector<KnownFile> known;
        for (const SplitPart& part : parts) known.emplace_back(part.file);
        for (size_t s = 0; s < sources.size() && !known.empty(); ++s)
        {
            const KnownFile src(fsPath(sources[s]));
            std::string image;
            const KnownFile disc(discImage::split(sources[s], &image, nullptr) ? fsPath(image) : src.path);
            for (const KnownFile& part : known)
                if (src.is(part) || disc.is(part))
                    throw UsageError("The source " + sources[s] +
                                     (src.path.filename() == part.path.filename()
                                          ? std::string(" has the name of")
                                          : " is " + fileText(part.path.filename()) + ",") +
                                     " a part of the split output " + dstFile +
                                     ", and writing that part would destroy it. Choose another output name.");
        }
    }
    if (!std::filesystem::exists(out, ec))
        return;
    const KnownFile target(out);
    std::vector<KnownFile> discFolders;
    if (std::filesystem::is_directory(out, ec) && !ec)
    {
        // (by the name the folder has: Windows takes one given with a blank at its end for the same folder, but not
        // the folders in it)
        std::filesystem::path disc = std::filesystem::canonical(out, ec);
        if (ec)
            disc = out;
        for (const char* sub : {"BDMV", "CERTIFICATE"})
            if (KnownFile folder(disc / sub); folder.numbers.known)
                discFolders.push_back(std::move(folder));
    }
    std::vector<KnownFile> library;
    if (!discFolders.empty())
        for (const std::string& name : discMetaFiles(discMeta)) library.emplace_back(fsPath(name));
    const auto isLibrary = [&](const std::filesystem::path& p)
    {
        const KnownFile file(p);
        return std::any_of(library.begin(), library.end(), [&](const KnownFile& one) { return one.is(file); });
    };
    std::map<std::filesystem::path, const char*> folders;  // of the sources: the folder of the disc each is in, or none
    const auto discFolderOf = [&](const std::filesystem::path& p) -> const char*
    {
        for (const KnownFile& folder : discFolders)
            if (pathIsInside(p, folder))
                return folder.path.filename() == "BDMV" ? "BDMV" : "CERTIFICATE";
        return nullptr;
    };
    for (const std::string& name : sources)
    {
        const std::filesystem::path src = fsPath(name);  // a source named in a code page (fsPath)
        if (KnownFile(src).is(target))
            throw UsageError("The output " + dstFile + " is one of the source files (" + name +
                             "), and writing it would destroy that source. Choose another output name.");
        if (std::string image; discImage::split(name, &image, nullptr) && KnownFile(fsPath(image)).is(target))
            throw UsageError("The output " + dstFile + " is the disc image the source " + name +
                             " is read from, and writing it would destroy that source. Choose another output "
                             "name.");
        if (discFolders.empty())
            continue;
        // the levels of a folder are opened once for all the sources in it; a link leads elsewhere than its folder
        const std::filesystem::path dir = src.has_parent_path() ? src.parent_path() : std::filesystem::path(".");
        auto known = folders.find(dir);
        if (known == folders.end())
            known = folders.emplace(dir, discFolderOf(dir)).first;
        const char* sub = known->second;
        if (std::error_code link; sub == nullptr && std::filesystem::is_symlink(src, link))
            sub = discFolderOf(src);
        // The title and the pictures of the disc that is replaced can be those of the new one: the new disc is written
        // whole, with them in it, before it takes the place of the old one.
        if (sub != nullptr && !isLibrary(src))
            throw UsageError("The output folder " + dstFile + " holds the source " + name + " in its " + sub +
                             " folder, and writing the disc there would destroy that source. Choose "
                             "another output folder.");
    }
}

// ** THE FILES OF SAVE-SRT ARE CHECKED BEFORE ANYTHING IS WRITTEN. ** Each .srt is opened with its first subtitle,
// in the middle of the mux: two tracks naming one .srt failed there, with an empty output and part of the .srt left
// behind, and a .srt named as the output itself did the same. A .srt named as a source of another track would empty
// that source while it is read. The names are compared as the system does, also for files that do not exist yet.
static void refuseSaveSrtClash(const MuxerManager& muxerManager, const std::string& dstFile, KeepOldOutput& keepOld)
{
    // Where both files are there, or one of them, the drive says whether the names are one file. Of two names that are
    // not there yet it cannot be asked: they are one file where they are the same name to the system, in one folder.
    const auto sameName = [](const std::string& a, const std::string& b)
    {
        std::error_code ec;
        const std::filesystem::path pa = std::filesystem::absolute(fsPath(a), ec);
        if (ec)
            return false;
        const std::filesystem::path pb = std::filesystem::absolute(fsPath(b), ec);
        if (ec)
            return false;
        std::error_code ea, eb;
        const bool thereA = std::filesystem::exists(pa, ea);
        const bool thereB = std::filesystem::exists(pb, eb);
        if (!ea && !eb && (thereA || thereB))
            return thereA && thereB && KnownFile(pa).is(KnownFile(pb));
#ifdef _WIN32
        const auto alike = [](const std::filesystem::path& x, const std::filesystem::path& y)
        { return sameFileName(x.native(), y.native()); };
#else
        const auto alike = [](const std::filesystem::path& x, const std::filesystem::path& y) { return x == y; };
#endif
        if (!alike(pa.filename(), pb.filename()))
            return false;
        if (std::filesystem::equivalent(pa.parent_path(), pb.parent_path(), ec) && !ec)
            return true;
        const std::filesystem::path ca = std::filesystem::weakly_canonical(pa, ec);
        if (ec)
            return false;
        const std::filesystem::path cb = std::filesystem::weakly_canonical(pb, ec);
        return !ec && alike(ca, cb);
    };
    std::vector<std::string> saved;
    const std::vector<std::string> sources = muxerManager.filesRead();
    // A link to a file that is not there yet stands for that file, which is the one written (saveSrtWrittenName). The
    // parts of a split output are named and placed by the name as given, beside such a link (KeepOldOutput::forFile).
    const bool parts = muxerManager.splitAsked() && strToUpperCase(extractFileExt(dstFile)) != "ISO";
    const std::string written = parts ? dstFile : saveSrtWrittenName(dstFile);
    for (const auto& si : muxerManager.getStreamInfo())
    {
        const auto it = si.m_addParams.find("save-srt");
        if (it == si.m_addParams.end() || si.m_addParams.count("keep-text"))
            continue;  // keep-text ignores save-srt
        const std::string name = unquoteStr(it->second);
        if (name.empty())
            continue;
        for (const std::string& other : saved)
            if (sameName(saveSrtWrittenName(name), saveSrtWrittenName(other)))
                THROW(ERR_USAGE, "Two tracks write their subtitles with save-srt to the same file "
                                     << name << ". Give each track a file of its own.")
        if (sameName(name, dstFile) || sameName(saveSrtWrittenName(name), written))
            THROW(ERR_USAGE, "save-srt names the output "
                                 << dstFile
                                 << ", and the subtitles would be written over it. Give the .srt another name.")
        for (const std::string& srcName : sources)
            if (sameName(name, srcName))
                THROW(ERR_USAGE, "save-srt names the source "
                                     << srcName
                                     << ", and writing the subtitles would destroy it. Give the .srt another name.")
        saved.push_back(name);
    }
    // what is read from here on may be what the job wrote
    readFiles::stop();
    // each file save-srt writes is held as the output is (KeepOldOutput::lockSaveSrt); --scan writes none
    if (!dryRun::enabled())
    {
        for (const std::string& name : saved)
            if (!keepOld.lockSaveSrt(name))
                THROW(ERR_USAGE, "Two tracks write their subtitles with save-srt to the same file "
                                     << name << ". Give each track a file of its own.")
    }
    else
    {
        for (const std::string& name : saved) KeepOldOutput::refuseSaveSrtLink(name);
    }
}

// ** THE DISC'S TITLE AND PICTURES, BDMV/META/DL (#30). ** A Blu-ray disc muxed from a disc keeps the title and the
// pictures of that disc, which a player such as the PS3 shows; they were left behind, and the disc showed as a blank
// one named BDMV. --meta-dir names a folder of one's own instead, and --meta-dir=none writes none, as earlier versions
// did. Read before the mux, so that a folder that cannot be used stops the job before the hours of the mux.
static DiscMeta chooseDiscMeta(const MuxerManager& muxerManager)
{
    const std::string& dir = muxerManager.getMetaDir();
    if (strToLowerCase(dir) == "none")
    {
        LTRACE(LT_INFO, 2, "--meta-dir=none: the disc gets no title and no pictures (BDMV/META/DL).");
        return {};
    }
    if (!dir.empty())
    {
        DiscMeta meta = readGivenDiscMeta(dir);
        LTRACE(LT_INFO, 2, "The disc's title and pictures, from --meta-dir: " << describeDiscMeta(meta));
        return meta;
    }
    // The first source on a disc that has them, in the order of the tracks: the video's disc, as a rule
    for (const auto& si : muxerManager.getStreamInfo())
        for (const auto& source : si.m_sourceFiles)
            if (DiscMeta meta = discMetaOfSource(source); !meta.empty())
            {
                LTRACE(LT_INFO, 2,
                       "The disc's title and pictures are kept from the source disc: " << describeDiscMeta(meta));
                return meta;
            }
    return {};
}

static DiscMeta discMetaForMux(const MuxerManager& muxerManager)
{
    DiscMeta meta = chooseDiscMeta(muxerManager);
    // The files of it are read when the disc is written; they are sources from here on
    for (const std::string& name : discMetaFiles(meta)) readFiles::note(name);
    return meta;
}

static void warnMetaDirIgnored(const MuxerManager& muxerManager)
{
    if (muxerManager.getNoNavigation())
        LTRACE(LT_WARN, 2,
               "Warning: --no-navigation leaves index.bdmv and MovieObject.bdmv out of a disc folder, and this job "
               "makes no disc. It was ignored.");
    if (!muxerManager.getMetaDir().empty())
        LTRACE(LT_WARN, 2,
               "Warning: --meta-dir gives a Blu-ray disc its title and pictures, and this job makes no Blu-ray disc. "
               "It was ignored.");
}

// A video track that wrote no picture and whose reader says why (a stream without parameter sets): that reason is
// given (checkEmptyTracks), not the share of the source read, which said that the mux had stopped early
static bool trackWithoutPicturesSaysWhy(const MuxerManager& muxerManager)
{
    for (const StreamInfo& si : muxerManager.getStreamInfo())
    {
        const auto* video = dynamic_cast<const MPEGStreamReader*>(si.m_streamReader);
        if (video != nullptr && strStartWith(si.m_codec, "V_") && video->getWrittenFrames() == 0 &&
            !video->emptyTrackReason().empty())
            return true;
    }
    return false;
}

static void checkSourceConsumed(MuxerManager& muxerManager)
{
    const int64_t total = muxerManager.totalSize();
    if (total <= 0 || muxerManager.getCutStart() > 0 || muxerManager.getCutEnd() > 0)
        return;
    const int64_t done = muxerManager.getDemuxedSize();
    if (done >= total)
        return;
    const double pct = static_cast<double>(done) / static_cast<double>(total) * 100.0;
    if (pct >= 99.0 || trackWithoutPicturesSaysWhy(muxerManager))
        return;
    // Nothing of the sources at all, as from a .sup of one END segment: "0.0 percent read" said that the job had
    // stopped early, where the sources hold nothing to mux.
    if (done == 0)
        THROW(ERR_SOURCE, "No track of the meta file gave anything to mux: its sources hold "
                              << total << " bytes, and none of them is data of its track. Nothing was written.")
    THROW(ERR_SOURCE, "The mux stopped before the source was finished: "
                          << doubleToStr(pct, 1) << " percent read, " << done << " bytes of " << total
                          << ". The output is incomplete. This is not a warning: the job did not do "
                             "what it was asked to do.")
}

// How a read the system refused (failedReads) is told at the end of the run
static bool g_readErrorDone = false;  // it was, or it left nothing out
static bool g_listing = false;        // the run lists a source

// For a run that is no job with an output (a listing, an image of a folder, a sample), and the reason beside the error
// of a job that ended with another one before it. ** A LISTING WITH A READ ERROR ENDS WITH AN ERROR TOO. ** It is shown
// as far as it goes, but a script must not take it for a whole one; only a read that a look aside met and the listing
// did not need (takeSkipped) is a warning. The window adds only a file whose listing ends well.
static int withReadErrors(const int exitCode)
{
    if (g_readErrorDone || exitCode == ExitCode::Stopped)
        return exitCode;
    const std::string skipped = failedReads::takeSkipped();
    const bool alone = exitCode == ExitCode::Done || exitCode == ExitCode::ScanWarnings;
    if (g_listing && alone && !failedReads::any())
    {
        if (!skipped.empty())
            LTRACE(LT_WARN, 2,
                   "Warning: a file could not be read to its end: " << skipped << ". The listing may be incomplete.");
        return exitCode;
    }
    if (!failedReads::any())
        return exitCode;
    const char* const end = !alone      ? "."
                            : g_listing ? ". The listing is incomplete."
                                        : ". The result may be incomplete.";
    const std::string text = (alone ? "Error: A file could not be read to its end: " : "There was a read error: ") +
                             failedReads::reason() + end;
    if (jsonListing::active)
        jsonListing::failAlso(text);
    else
        LTRACE(LT_ERROR, 2, text);
    return alone || exitCode == ExitCode::Usage ? ExitCode::Source : exitCode;  // (a time behind what was read)
}

// An MP4 or Matroska source that was cut off is read as far as it goes, and the job then ends with an error that says
// what is missing, unless --cut-end stops before the first of it.
static void checkSourcesCutOff(const MuxerManager& muxerManager)
{
    // from: in the file's own time, as the error says it; at: where that falls in the output, which --cut-end counts on
    const auto check = [&muxerManager](const std::string& file, const double from, const unsigned track,
                                       const char* what, const double at)
    {
        if (muxerManager.getCutEnd() > 0 && static_cast<double>(muxerManager.getCutEnd()) / INTERNAL_PTS_FREQ <= at)
            return;
        THROW(ERR_SOURCE, "The source " << file << " is cut off: " << what << ", in track " << track << " from "
                                        << doubleToStr(from, 3)
                                        << " s on. The output holds what the file has and is incomplete.")
    };
    // The files a line reads for its track: those of a join or a playlist, without the AC-3 file merge-ac3-file adds
    const auto filesOf = [](const StreamInfo& si)
    {
        std::vector<std::string> files =
            si.m_sourceFiles.empty() ? std::vector<std::string>{si.m_streamName} : si.m_sourceFiles;
        if (const auto merge = si.m_addParams.find("merge-ac3-file");
            merge != si.m_addParams.end() && files.size() > 1 &&
            unquoteStr(trimStr(files.back())) == unquoteStr(trimStr(merge->second)))
            files.pop_back();
        return files;
    };
    const auto named = [](const std::string& f, const std::string& file) { return unquoteStr(trimStr(f)) == file; };
    // An MP4: each cut track of it the job muxes, also as a sub-track (a layer of a dual layer Dolby Vision track) or
    // as the AC-3 core merge-ac3-track takes for a TrueHD line. Its other tracks are whole, unless the file is
    // fragmented: the fragments after the cut are missing for every track, and only the track whose fragment the cut
    // fell in was recorded. A line whose first file it is starts it at 0; a join at each place its mux read opened
    // it, and none where a join never reached it (a --cut-end before it).
    for (const auto& [file, cut] : MovDemuxer::cutOffFiles())
        for (const StreamInfo& si : muxerManager.getStreamInfo())
        {
            const std::vector<std::string> files = filesOf(si);
            if (std::none_of(files.begin(), files.end(), [&](const std::string& f) { return named(f, file); }))
                continue;
            std::vector<unsigned> own{
                static_cast<unsigned>(SubTrackFilter::isSubTrack(si.m_pid) ? si.m_pid >> 16 : si.m_pid)};
            if (const auto core = si.m_addParams.find("merge-ac3-track");
                core != si.m_addParams.end() && si.m_codec == "A_MLP")
                own.push_back(static_cast<unsigned>(strToInt32(core->second.c_str())));
            for (const auto& [track, from] : cut.tracks)
                if (cut.fragmented || std::find(own.begin(), own.end(), track) != own.end())
                {
                    const char* what = "its index lists data past the end of the file";
                    if (named(files.front(), file))
                        check(file, from, track, what, from);
                    if (files.size() > 1)
                        for (const double joinStart : cut.joinStarts) check(file, from, track, what, joinStart + from);
                }
        }
    // A Matroska file ends where it is cut, so every track of it the job muxes is judged: a line of the file alone by
    // where the reads of the file alone put the cut, a join or a play timeline by where its parts put it. A read that
    // never reached the cut put it nowhere. A cut file no line names is judged from its own start, so that it is
    // never let through.
    for (const auto& [file, cut] : MatroskaDemuxer::cutOffFiles())
    {
        const char* what = "a block runs past the end of the file";
        bool isNamed = false;
        for (const StreamInfo& si : muxerManager.getStreamInfo())
        {
            const std::vector<std::string> files = filesOf(si);
            if (std::none_of(files.begin(), files.end(), [&](const std::string& f) { return named(f, file); }))
                continue;
            isNamed = true;
            // a line of one file can be a play timeline of it as well (an ordered edition), whose read put the cut
            // as a part: such a line is judged by both, which only ever makes it the stricter
            for (const double at : cut.joinAt) check(file, cut.from, cut.track, what, at);
            if (files.size() == 1)
                for (const double at : cut.aloneAt) check(file, cut.from, cut.track, what, at);
        }
        if (!isNamed)
            check(file, cut.from, cut.track, what, 0);
    }
}

// ** AN AUDIO OR VIDEO TRACK THAT GAVE NOTHING IS A FAILED JOB. **
// It was only a warning after "Mux successful complete" and exit 0, so a meta line that named the wrong codec, an
// AC-3 file as HEVC or an H.264 file as A_MLP, left an output without that track, or an empty one, that a script took
// for a good one. Audio and video are what the job was asked for, so it now ends with an error before success is
// said, and an existing output of the same name is kept. A cut may leave a short track with nothing in its range, and a
// subtitle track may have nothing to show, so those stay a warning (reportEmptyTracks).
static bool isEmptyTrack(const StreamInfo& si)
{
    const AbstractStreamReader* reader = si.m_streamReader;
    return reader != nullptr && reader->getDeliveredFrames() == 0;  // -1 means this reader does not count
}

// ** NO DATA IS NOT A WRONG CODEC. ** Why a track gave no frame, where its reader cannot tell: a track of which
// the source handed on no data at all (a sample of the first seconds of a film, before its first subtitle) was told
// that the usual reason is a codec on the meta line that is not the file's, which no codec could change. That stays
// the reason where data came and nothing in it was recognised, the case it was written for.
static std::string noFrameReason(const StreamInfo& si)
{
    if (si.m_readCnt == 0)
        return "The source holds no data of this track in the part that was read, so nothing was there to recognise.";
    return "It was read as " + si.m_codec +
           ", and nothing in it was recognised as that. The usual reason is that the codec on the meta line is not "
           "the codec the file holds. List the file on its own to see what tsMuxeR makes of it.";
}

static std::string emptyTrackText(const StreamInfo& si)
{
    const auto trackParam = si.m_addParams.find("track");
    std::ostringstream who;
    if (trackParam != si.m_addParams.end() && !trackParam->second.empty())
        who << "track " << trackParam->second << " of ";
    who << (si.m_fullStreamName.empty() ? ("\"" + si.m_streamName + "\"") : si.m_fullStreamName);
    const std::string reason = si.m_streamReader ? si.m_streamReader->emptyTrackReason() : std::string();
    who << " produced no frames at all. " << (!reason.empty() ? reason : noFrameReason(si));
    return who.str();
}

static bool isAudioOrVideoLine(const StreamInfo& si)
{
    return strStartWith(si.m_codec, "A_") || strStartWith(si.m_codec, "V_");
}

static std::string trackSourceName(const StreamInfo& si)
{
    return si.m_fullStreamName.empty() ? ("\"" + si.m_streamName + "\"") : si.m_fullStreamName;
}

static constexpr const char* WRONG_CODEC_HINT =
    "The usual reason is that the codec on the meta line is not the codec the file holds. List the file on its own to "
    "see what tsMuxeR makes of it. The output is incomplete.";

// ** A DAMAGED FILE OF THE RIGHT CODEC WAS CALLED ANOTHER CODEC. ** Noise over more than half of an AC-3 file is
// refused by the rules below as it should be, but the message gave a wrong codec as the usual reason, although every
// frame found was AC-3 at one rate. Where the frames found are many and keep one rate and channel layout, as a real
// stream does and the frames found by chance in other data do not (see the rule for sync changes), both are said.
static const char* lossHint(const SimplePacketizerReader& audio)
{
    if (audio.getDeliveredFrames() >= 20 && audio.getSyncChanges() == 0)
        return "The frames that were found are all of this codec at one sample rate, so either the file is badly "
               "damaged or the codec on the meta line is not the codec the file holds. List the file on its own to "
               "see what tsMuxeR makes of it. The output is incomplete.";
    return WRONG_CODEC_HINT;
}

// ", its tags, padding and damaged last frame left aside," for the parts a rule left aside, or nothing
static std::string leftAside(const bool tags, const bool padding, const bool lastFrame)
{
    std::vector<const char*> parts;
    if (tags)
        parts.push_back("tags");
    if (padding)
        parts.push_back("padding");
    if (lastFrame)
        parts.push_back("damaged last frame");
    if (parts.empty())
        return "";
    std::string text = ", its ";
    for (size_t i = 0; i < parts.size(); ++i)
    {
        if (i > 0)
            text += i + 1 == parts.size() ? " and " : ", ";
        text += parts[i];
    }
    return text + " left aside,";
}

static void checkEmptyTracks(const MuxerManager& muxerManager);

// ** A READ THE SYSTEM REFUSED ENDS THE JOB WITH AN ERROR ** (failedReads): what it wrote is cut short there, and kept.
// So does one whose --cut-end came before the refused read, where the reading ahead met it. The reading threads are
// ended first: a refused read takes a drive seconds, and one still in hand here came after "Mux successful complete". A
// job that got nothing at all says so for its tracks.
static void checkReads(const MuxerManager& muxerManager, KeepOldOutput& keepOld)
{
    readManager.stop();
    const std::vector<StreamInfo>& tracks = muxerManager.getStreamInfo();
    // what only ffmpeg read (convert=): it takes a refused read for the end of the file and ends well
    std::vector<std::string> readHere;
    for (const StreamInfo& si : tracks)
    {
        readHere.push_back(si.m_streamName);
        readHere.insert(readHere.end(), si.m_sourceFiles.begin(), si.m_sourceFiles.end());
    }
    if (!failedReads::any())
        audioConvert::readSources(readHere);
    if (!failedReads::any())
        return;
    if (std::all_of(tracks.begin(), tracks.end(), isEmptyTrack))
        checkEmptyTracks(muxerManager);
    keepOld.keepNewOutput(true);
    g_readErrorDone = true;
    THROW(ERR_SOURCE,
          "A file could not be read to its end: "
              << failedReads::reason()
              << (dryRun::enabled() ? ". The scan is incomplete." : ". What this job wrote may be incomplete."))
}

static void checkEmptyTracks(const MuxerManager& muxerManager)
{
    const bool cut = muxerManager.getCutStart() > 0 || muxerManager.getCutEnd() > 0;
    for (const StreamInfo& si : muxerManager.getStreamInfo())
    {
        if (cut)
            break;
        if (isAudioOrVideoLine(si) && isEmptyTrack(si))
            THROW(ERR_SOURCE, "The " << emptyTrackText(si) << " The output is incomplete.")
        // The same for audio of which a few frames were found by chance and the rest dropped: AC-3 named A_AAC gave
        // a third of its bytes as "AAC" and a warning. More than half of the data that could not be used is not a
        // damaged track but another codec.
        const auto audio = dynamic_cast<const SimplePacketizerReader*>(si.m_streamReader);
        if (audio == nullptr || !strStartWith(si.m_codec, "A_"))
            continue;
        // The tags are left aside here as in the rule below: getLostSize does not count the bytes of the tags at the
        // end, so a big one no longer stands for lost data, and the bytes read are counted without them too.
        // The padding among the lost bytes is left aside on both sides, as in the rule below (getLostPadBytes).
        const int64_t total = audio->getReadSize();
        const int64_t tags = (std::min)(audio->getTagBytes(), total);
        const int64_t lostPad = (std::min)(audio->getLostPadBytes(), total - tags);
        // ** A DAMAGED LAST FRAME IS THE CODEC, NOT ANOTHER ONE. ** Once the bytes of a damaged last frame were
        // counted as lost, a file of one good AC-3 frame, one junk byte and a damaged last frame (769 of its 1537
        // bytes lost) was refused as the wrong codec, where the frames rule below passes it and 4.0.0 muxed it. That
        // frame is whole by a header of the codec, so it is left aside on both sides as the padding is
        // (getLostFrameBytes).
        const int64_t lostFrame = (std::min)(audio->getLostFrameBytes(), total - tags - lostPad);
        const int64_t lost = audio->getLostSize() - lostPad - lostFrame;
        const int64_t notTags = total - tags - lostPad - lostFrame;
        if (notTags > 0 && lost > notTags / 2)
            THROW(ERR_SOURCE, trackSourceName(si)
                                  << ": " << lost << " bytes of the " << notTags << " read for this track as "
                                  << si.m_codec << leftAside(tags > 0, lostPad > 0, lostFrame > 0)
                                  << " could not be used, more than half of it. " << lossHint(*audio))
        // ** WHAT THE LOSS LEAVES OUT. ** It does not count what comes before the first frame and after the last, on
        // purpose (a stream may begin in the middle of a frame and end with a tag), so a WAV file named A_MP3 that
        // gave two frames at its start lost nothing of its 8 MB and passed with 1.7 KB of output. The frames have to
        // carry half of what was read, the tags and the padding left aside (getPadBytes: zeros or 0xFF are no codec).
        // LPCM has a reader of its own and its own loss count.
        const int64_t pad = (std::min)(audio->getPadBytes(), total - tags);
        const int64_t besideTags = total - tags - pad;
        const char* const aside = tags > 0 && pad > 0 ? ", its tags and padding left aside,"
                                  : tags > 0          ? ", its tags left aside,"
                                  : pad > 0           ? ", its padding left aside,"
                                                      : "";
        if (si.m_codec != "A_LPCM" && besideTags > 0 && audio->getFrameBytes() < besideTags / 2)
            THROW(ERR_SOURCE, trackSourceName(si)
                                  << ": only " << audio->getFrameBytes() << " of the " << besideTags
                                  << " bytes read for this track as " << si.m_codec << aside
                                  << " are frames of that codec, less than half of it. " << lossHint(*audio))
        // ** FRAMES FOUND ONE BY ONE, EACH WITH ANOTHER RATE. ** The AAC sync word turns up in PCM often enough that
        // two thirds of a WAV file named A_AAC became "frames", every one found after the one before failed, and with
        // another sample rate or channel count nearly every time. A real stream found again after damage keeps them.
        const int64_t frames = audio->getDeliveredFrames();
        if (frames >= 20 && audio->getSyncChanges() * 10 > frames)
            THROW(ERR_SOURCE, trackSourceName(si)
                                  << ": the sample rate or the channels changed at " << audio->getSyncChanges()
                                  << " of the " << frames << " frames read as " << si.m_codec
                                  << "; a real stream keeps them. " << WRONG_CODEC_HINT)
    }
    // ** VIDEO OF ANOTHER CODEC. ** A video reader passed a track as soon as one picture was found, and other data
    // has start codes too (DTS, TrueHD and MPEG-2 video have many), some of them followed by what passes for a
    // parameter set or a slice: DTS named as HEVC gave 2,633 "pictures" and "Mux successful". Each reader counts the
    // units it cannot use (MPEGStreamReader::unusableUnit). Real video has at most a few bytes in a thousand of them,
    // also when damaged, as damage seldom makes a start code; other data read as video has from 71 % up.
    for (const StreamInfo& si : muxerManager.getStreamInfo())
    {
        if (cut)
            break;
        auto* video = dynamic_cast<MPEGStreamReader*>(si.m_streamReader);
        if (video == nullptr || !strStartWith(si.m_codec, "V_"))
            continue;
        const int64_t unusable = video->getUnusableBytes();
        if (si.m_readCnt > 0 && unusable > si.m_readCnt / 2)
            THROW(ERR_SOURCE, trackSourceName(si)
                                  << ": " << unusable << " bytes of the " << si.m_readCnt << " read for this track as "
                                  << si.m_codec << " are in units that "
                                  << (dynamic_cast<H264StreamReader*>(video) ? std::string("H.264")
                                                                             : video->getCodecInfo().displayName)
                                  << " does not allow or that cannot be what they say, more than half of it. "
                                  << WRONG_CODEC_HINT)
    }
    // ** PICTURES READ, NONE WRITTEN. ** The pictures of an HEVC or VVC stream before its first parameter sets are
    // counted and left out (passPictureLeftOut), so a stream without any had frames by the count above, and its empty
    // output was called a success.
    for (const StreamInfo& si : muxerManager.getStreamInfo())
    {
        if (cut)
            break;
        const auto* video = dynamic_cast<const MPEGStreamReader*>(si.m_streamReader);
        if (video != nullptr && strStartWith(si.m_codec, "V_") && video->getDeliveredFrames() > 0 &&
            video->getWrittenFrames() == 0)
            THROW(ERR_SOURCE, "The " << emptyTrackText(si) << " The output is incomplete.")
    }
    // ** AN OUTPUT OF NOTHING IS NOT A SUCCESS. ** A subtitle track may have nothing to show beside other tracks, but a
    // job none of whose tracks read anything, as an empty .sup muxed alone, said "Mux successful complete" and left an
    // output of 0 bytes. After the checks above, which name the track where it is audio or video.
    bool anyData = false;
    for (const StreamInfo& si : muxerManager.getStreamInfo()) anyData = anyData || si.m_readCnt > 0;
    if (!muxerManager.getStreamInfo().empty() && !anyData)
        THROW(ERR_SOURCE, "No track of the meta file read any data from its source. Nothing was written.")
}

static void reportEmptyTracks(const MuxerManager& muxerManager)
{
    const bool cut = muxerManager.getCutStart() > 0 || muxerManager.getCutEnd() > 0;
    for (const StreamInfo& si : muxerManager.getStreamInfo())
    {
        const AbstractStreamReader* reader = si.m_streamReader;
        if (reader == nullptr)
            continue;
        const int64_t frames = reader->getDeliveredFrames();
        if (frames != 0)  // -1 means this reader does not count, so nothing can be said
            continue;

        const auto trackParam = si.m_addParams.find("track");
        std::ostringstream who;
        if (trackParam != si.m_addParams.end() && !trackParam->second.empty())
            who << "track " << trackParam->second << " of ";
        who << (si.m_fullStreamName.empty() ? ("\"" + si.m_streamName + "\"") : si.m_fullStreamName);

        // A subtitle track of a cut may have nothing in the cut's range, which is no fault of its codec: it was given
        // the wrong-codec text all the same
        if (cut && strStartWith(si.m_codec, "S_"))
        {
            LTRACE(LT_WARN, 2,
                   "Warning: " << who.str() << " (" << si.m_codec
                               << ") has no subtitle in the muxed range (--cut-start/--cut-end), so its track in the "
                                  "output is empty. Leave the track out if it is not wanted.");
            continue;
        }
        if (const std::string reason = reader->emptyTrackReason(); !reason.empty())
        {
            LTRACE(LT_WARN, 2, "Warning: " << who.str() << " produced no frames at all. " << reason);
            continue;
        }
        LTRACE(LT_WARN, 2, "Warning: " << who.str() << " produced no frames at all. " << noFrameReason(si));
    }
}

// The tracks of a run in the report (--report): what each was read as, what it handed on and what it left out
static void writeReportTracks(const MuxerManager& muxerManager)
{
    diagReport::section("Tracks");
    int number = 0;
    for (const StreamInfo& si : muxerManager.getStreamInfo())
    {
        std::ostringstream line;
        line << "Track " << ++number << ": " << si.m_codec << ", "
             << nameAlias::shown(si.m_fullStreamName.empty() ? "\"" + si.m_streamName + "\"" : si.m_fullStreamName);
        for (const auto& [key, value] : si.m_addParams) line << ", " << key << (value.empty() ? "" : "=" + value);
        diagReport::text(line.str());
        AbstractStreamReader* const reader = si.m_streamReader;
        if (reader == nullptr)
        {
            diagReport::text("  not opened");
            continue;
        }
        std::ostringstream counts;
        const int64_t frames = reader->getDeliveredFrames();
        counts << "  read as " << reader->getCodecInfo().displayName << ", frames handed on "
               << (frames < 0 ? std::string("not counted") : std::to_string(frames)) << ", bytes used "
               << reader->getProcessedSize();
        const auto audio = dynamic_cast<SimplePacketizerReader*>(reader);
        if (audio)
            counts << ", bytes read " << audio->getReadSize() << ", lost " << audio->getLostSize() << " (padding "
                   << audio->getLostPadBytes() << "), tags " << audio->getTagBytes() << ", padding "
                   << audio->getPadBytes() << ", frame sync changes " << audio->getSyncChanges();
        diagReport::text(counts.str());
        if (audio == nullptr || audio->getLostSize() <= 0)
            continue;
        // where the lost bytes are, in the data of the track: for a file of its own, offsets in the file
        const auto ranges = audio->getLostRanges();
        constexpr size_t MAX_RANGES = 50;
        for (size_t i = 0; i < ranges.size() && i < MAX_RANGES; ++i)
            diagReport::text("    lost bytes " + std::to_string(ranges[i].first) + " to " +
                             std::to_string(ranges[i].second - 1));
        if (ranges.size() > MAX_RANGES)
            diagReport::text("    and " + std::to_string(ranges.size() - MAX_RANGES) + " more ranges");
    }
}

// Writes the tracks to the report when the run ends, by an error as well: made after the muxer, it is ended first
class ReportTracks
{
   public:
    explicit ReportTracks(const MuxerManager& muxerManager) : m_muxerManager(muxerManager) {}
    ~ReportTracks()
    {
        if (!diagReport::active)
            return;
        try
        {
            writeReportTracks(m_muxerManager);
        }
        catch (...)
        {
        }
    }
    ReportTracks(const ReportTracks&) = delete;
    ReportTracks& operator=(const ReportTracks&) = delete;

   private:
    const MuxerManager& m_muxerManager;
};

// The listing of a source in the report, as tsMuxeR <file> gives it: the parameters of every track of it, which the
// messages of a mux do not give
static void writeReportListing(const std::string& source, const std::string& title)
{
    diagReport::section(title);
    std::streambuf* const out = std::cout.rdbuf(nullptr);
    std::streambuf* const err = std::cerr.rdbuf(nullptr);
    const bool lastMsg = sLastMsg;
    diagReport::setListing(true);
    try
    {
        // a disc folder or image: its titles, as tsMuxeR <disc> lists them; the meta line names the title taken
        if (const std::string root = blurayDiscRoot(source); !root.empty())
            diagReport::text(describeDiscTitles(listDiscTitles(root, 120, false)));
        else if (const std::string videoTs = dvdVideoTs(source); !videoTs.empty())
            diagReport::text(describeDvdTitles(listDvdTitles(videoTs, 120, false)));
        else
            detectStreamReader(source.c_str(), nullptr, false);
    }
    catch (VodCoreException& e)
    {
        diagReport::text("Error: " + e.m_errStr);
    }
    catch (std::exception& e)
    {
        diagReport::text(std::string("Error: ") + e.what());
    }
    catch (...)
    {
        diagReport::text("Error of an unknown kind");
    }
    diagReport::setListing(false);
    std::cout.rdbuf(out);
    std::cerr.rdbuf(err);
    sLastMsg = lastMsg;
}

// The listing of each source of a mux in the report
static void writeReportListings()
{
    if (!diagReport::active || !diagReport::muxRun())
        return;
    // (not a pipe or a device: the mux refused it unread, and to list it would wait for a writer, or take its data)
    for (const std::string& source : diagReport::metaSources())
        if (!TSDemuxer::isStreamFile(source))
            writeReportListing(source, "Listing of " + source);
}

static std::string utf8Path(const std::filesystem::path& p)
{
    const std::u8string s = p.u8string();
    return {s.begin(), s.end()};
}

// ** --make-sample <source> <out.zip> ** (sampleCutter.h): the sample, the report of this run and, with --add-report,
// the report of the job that went wrong, in one zip to attach to a problem report. The report of this run lists the
// source, says how and where the sample was cut, and lists the sample, which shows that it opens. The names are
// replaced as in every report: the sample is "source1.mkv" in the zip, unless --report-keep-names is given.
static int runMakeSample(int argc, char** argv, const std::string& reportFile, const bool ownReport)
{
    sample::Request request;
    std::string zipName;
    std::string addReport;
    std::string sampleTitle;  // --title=<number> or main: the title of a disc the sample is taken of
    std::string error;
    std::vector<std::string> positional;
    int takes = 0;
    for (int i = 1; i < argc && error.empty(); ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--make-sample")
            continue;
        if (arg == "--from-start" || arg == "--from-end")
        {
            request.take = arg == "--from-start" ? sample::Take::Start : sample::Take::End;
            ++takes;
        }
        else if (strStartWith(arg, "--at="))
        {
            const std::string t = arg.substr(5);
            if (t.empty() || t.find_first_not_of("0123456789:.") != std::string::npos ||
                std::count(t.begin(), t.end(), ':') > 2)
                error = "Unknown --at value \"" + t + "\". It takes the time of the source, as h:mm:ss or seconds.";
            request.take = sample::Take::At;
            request.atSeconds = t.empty() ? 0 : timeToFloat(t);
            ++takes;
        }
        else if (strStartWith(arg, "--size="))
        {
            const std::string v = arg.substr(7);
            const int megabytes =
                v.empty() || v.find_first_not_of("0123456789") != std::string::npos || v.size() > 3 ? 0 : std::stoi(v);
            if (megabytes < 1 || megabytes > 24)
                error = "Unknown --size value \"" + v + "\". It takes the size of the sample in MB, 1 to 24.";
            request.maxBytes = static_cast<int64_t>(megabytes) * 1000000;
        }
        else if (strStartWith(arg, "--add-report="))
            addReport = unquoteStr(arg.substr(13));
        else if (strStartWith(arg, "--title="))
            sampleTitle = arg.substr(8);
        else if (std::string unknown = unknownOptionError(arg, " for --make-sample."); !unknown.empty())
            error = std::move(unknown);
        else
            positional.push_back(unquoteStr(arg));
    }
    if (error.empty() && positional.size() != 2)
        error =
            "Usage: tsMuxeR --make-sample <source> <out.zip> [--from-start | --from-end | --at=<time>] "
            "[--title=<number or main>] [--size=<MB>] [--add-report=<report file>] [--report-keep-names]";
    else if (error.empty() && takes > 1)
        error = "Give one of --from-start, --from-end and --at.";
    else if (error.empty() && !strEndWith(strToLowerCase(positional[1]), ".zip"))
        error = "The sample is written as a .zip file: name the output <name>.zip.";
    // The zip is written last, from a copy of the part taken: named as the source, it took the source's place without
    // a word, as it would take the place of the report of --add-report
    if (error.empty())
        for (const std::string& name : {positional[0], addReport})
            if (std::error_code ec;
                !name.empty() && std::filesystem::equivalent(fsPath(name), fsPath(positional[1]), ec) && !ec)
                error = "The output " + positional[1] + " is " + name +
                        ", which goes into the sample, and writing it would destroy that file. Choose another output "
                        "name.";
    File added;
    int64_t addedSize = 0;
    bool aboutSource = false;  // the refusal is about a file given, not about the command line (see below)
    if (error.empty() && !addReport.empty())
    {
        if (!added.open(addReport.c_str(), File::ofRead))
        {
            error = "The report " + addReport + " for --add-report cannot be opened.";
            aboutSource = true;
        }
        else
        {
            addedSize = added.size();
            added.close();
        }
    }
    // the zip stays under 25 MB, GitHub's limit for a file: the reports take their room from the sample
    constexpr int64_t ZIP_LIMIT = 25000000;
    constexpr int64_t ROOM_FOR_REPORT = 500000;
    if (error.empty() && request.maxBytes + addedSize + ROOM_FOR_REPORT > ZIP_LIMIT)
        request.maxBytes = ZIP_LIMIT - addedSize - ROOM_FOR_REPORT;
    if (error.empty() && request.maxBytes < 1000000)
        error = "The report of --add-report is too large to leave room for a sample under 25 MB.";
    // ** A FOLDER IS NO SOURCE OF A SAMPLE ON ITS OWN. ** A disc folder given without --title (a Blu-ray folder, a
    // DVD folder or its VIDEO_TS) was taken as a file of no bytes: the zip held a sample of 0 bytes, and the run said
    // the sample was written. A Blu-ray folder needs --title, and of any other folder one of its files is the source.
    if (std::error_code dirError;
        error.empty() && sampleTitle.empty() && std::filesystem::is_directory(fsPath(positional[0]), dirError))
        error = positional[0] +
                " is a folder. A sample is made of a file, or of a title of a Blu-ray disc folder or "
                "image with --title=main or --title=<number>; of a DVD, give one of its VOB files.";
    // ** WHAT IS WRONG ON THE COMMAND LINE ENDS WITH 1. ** Every refusal here ended with 2, the code of a source that
    // cannot be read, also an output not named .zip, an unknown option and the usage line (#74's kind of case)
    if (!error.empty())
    {
        const int code = aboutSource ? ExitCode::Source : ExitCode::Usage;
        LTRACE(LT_ERROR, 2, error);
        diagReport::close(code);
        if (ownReport)
            deleteFile(reportFile);
        return code;
    }
    request.source = positional[0];
    zipName = positional[1];
    request.keepNames = diagReport::keepingNames();
    diagReport::setOutput(std::string());  // the zip is written after the report is closed

    // ** THE COPY OF THE PART CARRIES THE NUMBER OF THE PROCESS. ** It was named by the time it was begun alone, which
    // nothing else knew: a run ended hard (Close in the window's sample dialog) left it in the temp folder, and the
    // window could not tell which file was the run's. It is tsMuxeR_sample_<process number>_<count> and the extension
    // of the source (the count of a clock): the window removes what begins with the number of the run it ended, and
    // the count keeps the name apart from what another user, or an earlier run of the same number, left in a temp
    // folder they share.
    std::string sampleFile =
        utf8Path(tempFolder() / ("tsMuxeR_sample_" + std::to_string(currentProcessId()) + "_" +
                                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())));
    int exitCode = 0;
    sample::Result result;
    // ** A SAMPLE OF A DISC TITLE. ** A sample was taken of a file only, and the fault of a disc title is in one of
    // its clips: the user had to find which clip the title plays at that time. A playlist as the source, or a disc
    // folder or image with --title=<number> or main, now gives the sample of the clip the title plays there: its first
    // clip, its last, or the one at the time of --at, which then counts in the title. The playlist and the clip
    // information file of that clip, a few kilobytes without picture or sound, go into the zip beside the sample.
    std::vector<std::string> titleLines;
    std::vector<std::string> titleFiles;
    // ** A TITLE WHOSE CLIP CANNOT BE READ GIVES ITS DISC FILES. ** A playlist that could not be read, or whose clip
    // was not there, gave no zip. The zip holds the playlist and the clip information file then, without a sample,
    // and this warning says so.
    std::string discFilesOnly;
    // ** ONE RUN OF A ZIP AT A TIME. ** The zip is written under a temporary name that carries the number of the
    // process, and two runs at the same time that wrote one zip in two containers (each process 1 there) wrote the
    // same temporary file. The zip has the lock of an output beside it now (OutputLock), where it is written, taken
    // before anything is: a second run that writes that zip is refused as a second run of an output is. The temporary
    // name is as it was.
    OutputLock zipLock;
    try
    {
        {
            std::string shownZip = zipName;  // with one form of separator, as an output is named in that line
#ifdef _WIN32
            std::replace(shownZip.begin(), shownZip.end(), '/', '\\');
#endif
            // a link the system does not follow to its file is not written through: no sample is made. One look
            // at the link gives that answer and the place, which is kept for the run.
            bool refused = false;
            std::string why;
            const std::string zipPlace = saveSrtFixPlace(zipName, refused, why);
            if (refused)
                throw OutputError(saveSrtLinkRefusedLine("The zip", shownZip, why));
            // ** A ZIP NAMED AS SOMETHING THAT IS NO FILE IS NOT PUT IN ITS PLACE. ** The zip is written beside its
            // name and then takes that name: a device, a pipe or a socket named as the zip was replaced by a plain
            // file, and a folder made the sample fail after the whole cut. Such a name is refused before anything is
            // written. On Windows the system tells only a folder from a file: the refusal is that of a folder there.
            if (const std::string kind = saveSrtNotAFile(zipName); !kind.empty())
                throw OutputError("The zip " + shownZip + " is " + kind + ", not a file, so nothing was written.");
            const std::filesystem::path zip = fsPath(zipPlace);
            zipLock.take(OutputLock::besideName(zip.has_parent_path() ? zip.parent_path() : std::filesystem::path("."),
                                                zip.filename().u8string()),
                         shownZip);
        }
        std::string playlist;
        if (!sampleTitle.empty())
            playlist = discTitlePlaylist(request.source, sampleTitle);
        else if (const std::string lower = strToLowerCase(request.source);
                 strEndWith(lower, ".mpls") || strEndWith(lower, ".mpl"))
            playlist = request.source;
        MPLSParser mpls;
        // the name of a file of the disc without its folders, whichever separator the path has
        const auto nameOnly = [](const std::string& path)
        {
            const size_t slash = path.find_last_of("/\\");
            return slash == std::string::npos ? path : path.substr(slash + 1);
        };
        if (!playlist.empty() && (!mpls.parse(playlist.c_str()) || mpls.m_playItems.empty()))
        {
            if (!fileExists(playlist))
                throw std::runtime_error("the playlist " + playlist + " cannot be read or plays no clip");
            discFilesOnly = "The playlist " + nameOnly(playlist) +
                            " cannot be read or plays no clip. The zip holds the playlist only, without a sample.";
            titleFiles.push_back(playlist);
        }
        else if (!playlist.empty())
        {
            const bool avchd = strEndWith(strToLowerCase(playlist), ".mpl");
            const std::string bdmv = extractFilePath(extractFilePath(playlist)) + getDirSeparator();  // .../BDMV/
            size_t item = request.take == sample::Take::End ? mpls.m_playItems.size() - 1 : 0;
            double before = 0;  // what the title plays before that clip, in seconds
            const auto length = [&](const size_t i)
            { return (mpls.m_playItems[i].OUT_time - mpls.m_playItems[i].IN_time) / 45000.0; };
            if (request.take == sample::Take::At)
            {
                while (item + 1 < mpls.m_playItems.size() && request.atSeconds >= before + length(item))
                    before += length(item++);
                // a time the title does not reach is a fault of the command line, as --title=9 of a disc of one
                // title is (exit code 1); it ended with 2, the code of a source that cannot be read
                if (request.atSeconds > before + length(item))
                    throw UsageError("the title is " + floatToTime(before + length(item)) +
                                     " long, and --at is after its end");
                request.atSeconds -= before;
            }
            else
                for (size_t i = 0; i < item; ++i) before += length(i);
            const std::string clip = mpls.m_playItems[item].fileName;
            const std::string clipFile =
                METADemuxer::clipNameAsOnDisc(bdmv + "STREAM" + getDirSeparator() + clip + ".", avchd ? "mts" : "m2ts");
            const bool clipThere = fileExists(clipFile);
            titleLines.push_back(
                "Source: " +
                std::string(sampleTitle.empty() ? "the playlist " : "title " + sampleTitle + ", playlist ") +
                nameOnly(playlist) + ", " + std::to_string(mpls.m_playItems.size()) +
                (mpls.m_playItems.size() == 1 ? " clip." : " clips."));
            titleLines.push_back("Sample of clip " + std::to_string(item + 1) + " of them, " + nameOnly(clipFile) +
                                 ", which the title plays from " + floatToTime(before) + " to " +
                                 floatToTime(before + length(item)) + "." +
                                 (request.take == sample::Take::At ? " --at counts from the start of that clip: " +
                                                                         floatToTime(request.atSeconds) + "."
                                                                   : ""));
            titleFiles.push_back(playlist);
            const std::string clpi = METADemuxer::clipNameAsOnDisc(bdmv + "CLIPINF" + getDirSeparator() + clip + ".",
                                                                   avchd ? "cpi" : "clpi");
            if (fileExists(clpi))
                titleFiles.push_back(clpi);
            if (!clipThere)
            {
                titleLines.pop_back();
                discFilesOnly = "The clip " + clip + " of the playlist is not there (" + nameOnly(clipFile) +
                                (fileExists(clpi) ? "). The zip holds the playlist and the clip information file only, "
                                                    "without a sample."
                                                  : "), nor its clip information file. The zip holds the playlist "
                                                    "only, without a sample.");
            }
            for (const std::string& line : titleLines) LTRACE(LT_INFO, 2, line);
            request.source = clipFile;
        }
    }
    catch (std::exception& e)
    {
        LTRACE(LT_ERROR, 2, "No sample was made: " << e.what());
        exitCode = aboutOutput(e)                  ? ExitCode::Output
                   : dynamic_cast<UsageError*>(&e) ? ExitCode::Usage
                                                   : ExitCode::Source;
    }
    catch (VodCoreException& e)
    {
        LTRACE(LT_ERROR, 2, "No sample was made: " << e.m_errStr);
        exitCode = ExitCode::of(e.m_errCode);
    }
    if (exitCode == 0 && !discFilesOnly.empty())
    {
        LTRACE(LT_WARN, 2, "Warning: " << discFilesOnly);
        diagReport::section("Sample");
        diagReport::text(discFilesOnly);
        for (const std::string& line : titleLines) diagReport::text(line);
        result.extraFiles = titleFiles;
    }
    else if (exitCode == 0)
        try
        {
            writeReportListing(request.source, "Listing of " + request.source);
            const char* take = request.take == sample::Take::Start ? "its start"
                               : request.take == sample::Take::End ? "its end"
                                                                   : "around a time";
            LTRACE(LT_INFO, 2,
                   "Making a sample of " << request.source << ": " << take << ", at most " << request.maxBytes / 1000000
                                         << " MB.");
            // the extension of the source, so that the sample is read as the source is
            const size_t dot = request.source.rfind('.');
            const size_t slash = request.source.find_last_of("/\\");
            const std::string ext = dot != std::string::npos && (slash == std::string::npos || dot > slash)
                                        ? request.source.substr(dot)
                                        : "";
            sampleFile += ext;
            diagReport::addFileName(sampleFile, "sample");
            result = sample::cut(request, sampleFile);
            for (const std::string& line : result.warnings) LTRACE(LT_WARN, 2, "Warning: " << line);
            diagReport::section("Sample");
            diagReport::text("Read as " + result.kind + ".");
            for (const std::string& line : result.lines) diagReport::text(line);
            for (const std::string& line : titleLines) diagReport::text(line);
            result.extraFiles.insert(result.extraFiles.end(), titleFiles.begin(), titleFiles.end());
            writeReportListing(sampleFile, "Listing of the sample");
        }
        catch (std::exception& e)
        {
            LTRACE(LT_ERROR, 2, "No sample was made: " << e.what());
            exitCode = aboutOutput(e)                  ? ExitCode::Output
                       : dynamic_cast<UsageError*>(&e) ? ExitCode::Usage
                                                       : ExitCode::Source;
        }
        catch (VodCoreException& e)
        {
            LTRACE(LT_ERROR, 2, "No sample was made: " << e.m_errStr);
            exitCode = ExitCode::of(e.m_errCode);
        }
    if (exitCode == 0)
    {
        const size_t dot = sampleFile.rfind('.');
        const std::string ext = dot == std::string::npos ? std::string() : sampleFile.substr(dot);
        const size_t slash = request.source.find_last_of("/\\");
        const std::string inZip = request.keepNames
                                      ? (slash == std::string::npos ? request.source : request.source.substr(slash + 1))
                                      : "source1" + ext;
        std::vector<std::pair<std::string, std::string>> entries = {{inZip, sampleFile}, {"report.txt", reportFile}};
        if (!discFilesOnly.empty())
            entries.erase(entries.begin());
        for (const auto& [added, file] : result.madeFiles) entries.emplace_back(inZip + added, file);
        if (!addReport.empty())
            entries.emplace_back("report of the job.txt", addReport);
        for (const std::string& extra : result.extraFiles)
        {
            const size_t s = extra.find_last_of("/\\");
            entries.emplace_back(s == std::string::npos ? extra : extra.substr(s + 1), extra);
        }
        diagReport::section("The zip");
        for (const auto& [name, file] : entries) diagReport::text(name);
        // ** "WRITTEN" WHEN IT IS. ** The line came before the zip was written: a zip that could not be written was
        // said to be written, and then refused. The report goes into the zip and is closed first, so it gets the line
        // as before; the screen gets it when the zip is complete.
        const std::string written =
            "The sample is written to " + zipName + ". Attach that file to the problem report: it holds " +
            (discFilesOnly.empty() ? inZip : std::string("the files of the disc")) + " and this run's report.";
        diagReport::traceShownLater(LT_INFO, written);
        exitCode = withReadErrors(exitCode);  // (the report tells it, and how this run ends)
        g_readErrorDone = failedReads::any();
        diagReport::close(exitCode);
        try
        {
            sample::writeZip(zipName, entries);
            LTRACE(LT_INFO, 2, written);
        }
        catch (std::exception& e)
        {
            LTRACE(LT_ERROR, 2, "The zip cannot be written: " << e.what());
            exitCode = ExitCode::Output;
        }
    }
    else
        diagReport::close(exitCode);
    deleteFile(sampleFile);
    for (const auto& made : result.madeFiles) deleteFile(made.second);
    if (ownReport)
        deleteFile(reportFile);
    return exitCode;
}

static void reportLostData(const MuxerManager& muxerManager)
{
    struct Entry
    {
        std::string who;
        std::string codec;
        int64_t lost;
        int64_t total;
        bool isJoin;
    };
    std::vector<Entry> hits;

    for (const StreamInfo& si : muxerManager.getStreamInfo())
    {
        const auto reader = dynamic_cast<SimplePacketizerReader*>(si.m_streamReader);
        if (reader == nullptr)
            continue;
        const int64_t lost = reader->getLostSize();
        // ** WHAT WAS READ, NOT WHAT GOT THROUGH. ** This was getProcessedSize(), which omits
        // anything the reader steps over on purpose, so a trailing tag made the denominator short
        // by exactly its own length: two files of IDENTICAL size with the SAME real loss printed
        // different totals. merge-ac3-track= braids a second stream in through its own path, and
        // getReadSize() counts that half where setBuffer never saw it.
        const int64_t total = reader->getReadSize();
        if (lost <= 0 || total <= 0)
            continue;

        // THE TRACK IS NAMED AS THE USER NAMED IT. The internal identifier is zero for every meta
        // line that carries no track number, which is every elementary stream, so two different
        // tracks both printed "track 0" and the number appeared nowhere else in the log.
        const auto trackParam = si.m_addParams.find("track");
        std::ostringstream who;
        if (trackParam != si.m_addParams.end() && !trackParam->second.empty())
            who << "track " << trackParam->second << " of ";
        // m_fullStreamName is the text as it was typed and ALREADY CARRIES ITS QUOTES. Adding
        // another pair printed a doubled quote around every path.
        const std::string name = si.m_fullStreamName.empty() ? ("\"" + si.m_streamName + "\"") : si.m_fullStreamName;
        who << name;

        // On a join the name is the WHOLE "a"+"b" string, so "list the file on its own" asks the
        // reader to paste that back, which prints a banner, one blank line and exit 0 - the same
        // thing tsMuxeR prints for a path that does not exist. extractFileList is the same splitter
        // the meta parser uses, so "a+b" inside ONE quoted path is not mistaken for a join.
        hits.push_back({who.str(), si.m_codec, lost, total, extractFileList(name).size() > 1});
    }

    if (hits.empty())
        return;

    const bool anyJoin = std::any_of(hits.begin(), hits.end(), [](const Entry& e) { return e.isJoin; });
    const bool allJoin = std::all_of(hits.begin(), hits.end(), [](const Entry& e) { return e.isJoin; });
    // ** THE SEAM CLAUSE NAMED ONLY ONE END OF THE SEAM, AND IT WAS THE WRONG ONE. ** It said "when
    // a joined part STARTS part way through a frame". The case measured is the opposite end: the
    // FIRST part does not END on a frame boundary, so its 975 byte tail cannot be used. A reader of
    // the old sentence checked whether any part began mid frame, found that none did, and was left
    // with two causes they could each disprove in one command.
    const std::string why =
        "That happens when the source is damaged, when a joined part does not begin or end on a "
        "frame boundary so the fragment at the seam cannot be used, or when the codec name on that "
        "line is not the one the track holds. ";
    // ** ONE CLOSING SENTENCE IS PRINTED FOR EVERY TRACK LISTED, SO IT HAS TO BE TRUE OF ALL OF
    // THEM. ** Choosing it on anyJoin told a track that is NOT a join to "List each part on its
    // own", when it has no parts to list. That is the same defect as the one fixed for the single
    // track shape, reappearing in the many track shape, which is why the mixed case is now a
    // fixture rather than an assumption: one ordinary file and one join, both losing data.
    const std::string advice = allJoin   ? "List each part on its own to see the codec name tsMuxeR reports for it."
                               : anyJoin ? "List each file, and each part of a join, on its own to see the codec name "
                                           "tsMuxeR reports for it."
                                         : "List the file on its own to see the codec name tsMuxeR reports for it.";

    if (hits.size() == 1)
    {
        const Entry& e = hits.front();
        std::ostringstream msg;
        msg << "Warning: " << e.who << ": " << e.lost << " bytes of the " << e.total << " read for this track as "
            << e.codec << " could not be used and were dropped. " << why << advice;
        LTRACE(LT_WARN, 2, msg.str());
        return;
    }

    std::ostringstream head;
    head << "Warning: " << hits.size() << " tracks lost data on the way through:";
    LTRACE(LT_WARN, 2, head.str());
    for (const Entry& e : hits)
    {
        std::ostringstream line;
        line << "  " << e.who << ": " << e.lost << " bytes of the " << e.total << " read for this track as " << e.codec
             << " could not be used and were dropped.";
        LTRACE(LT_WARN, 2, line.str());
    }
    LTRACE(LT_WARN, 2, why + advice);
}

// Ctrl+C (SIGINT) and SIGTERM during the mux loop stop the job there (MuxerManager::doMux), so that it ends as a failed
// job does and its unfinished output is removed; outside the loop, and at a second signal, the program ends at once,
// as it always did. After Ctrl+C the exit code stays that of the signal (endBySignal).
// ** A STOP THAT WAS ASKED FOR ENDS WITH EXIT CODE 4. ** A request to end (SIGTERM: a scheduler, a container being
// stopped, kill), the terminal being closed (SIGHUP) and, on Windows, the console window being closed or Ctrl+Break
// ended the program as the system ends one, with a code that differs by system and that a script could not tell from
// a crash. They end it with 4 now, in the loop and outside it. Ctrl+C in a terminal is left as it was: the shell
// that started the program sees it stopped by the signal, and a loop or a batch file around it stops too.
// ** A SECOND REQUEST DOES NOT CUT THE STOP SHORT. ** A job often gets the request twice: its terminal is closed and
// the batch that runs it passes the request on, or a service manager tells both. The second one ended the job at
// once, while it was removing its unfinished output, which then stayed. A request that comes while a stop is under
// way changes nothing now. A second Ctrl+C still ends the program at once, as it always did.
// ** NO REQUEST IS LOST AT THE END OF A LOOP. ** The handler sets the signal and then looks once more whether a loop
// is watching; the loop stops watching and then looks once more at the signal (stopAfterLoop). One of the two sees
// the other, so a request is either acted on by the loop or ends the program here.
static void onStopSignal(const int sig)
{
    if (stopSignal() != 0 && stopOnRequest(sig))
        return;
    if (stopSignal() == 0 && stopWatched())
    {
        setStopSignal(sig);
        if (stopWatched())
            return;
    }
    diagReport::signalNote(sig);
    OutputLock::removeHeld();
    if (stopOnRequest(sig))
        std::_Exit(ExitCode::Stopped);
    std::signal(sig, SIG_DFL);
    std::raise(sig);
}

#ifdef _WIN32
// The console window being closed, Ctrl+Break, the end of the session. Ctrl+C is left to the C runtime, which raises
// SIGINT (onStopSignal). The system calls this on a thread of its own. After a closed window or the end of a session
// it ends the program when this returns, after 5 seconds at the latest: the mux loop has that time to stop, remove
// its unfinished output and end with the code, so this waits. After Ctrl+Break the program goes on when this
// returns, to its own end, and the thread is free for the next key. The rules of onStopSignal hold here too.
static BOOL WINAPI onConsoleEvent(const DWORD event)
{
    if (event == CTRL_C_EVENT)
        return FALSE;
    const int sig = event == CTRL_BREAK_EVENT ? SIGBREAK : SIGTERM;
    bool taken = stopSignal() != 0;  // a stop is under way already
    if (!taken && stopWatched())
    {
        setStopSignal(sig);
        taken = stopWatched();
    }
    if (!taken)
    {
        diagReport::signalNote(sig);
        OutputLock::removeHeld();
        std::_Exit(ExitCode::Stopped);
    }
    if (event == CTRL_BREAK_EVENT)
        return TRUE;
    Sleep(INFINITE);
    return TRUE;
}

// ** A JOB OF A BATCH STOPS WHEN THE BATCH ENDS. ** The batch names itself to each job (batch::BATCH_PARENT). A hard
// end of the batch (taskkill /F, the window's Abort) left the job running unseen to its end, and it replaced its
// target (#70). The job now stops as on Ctrl+Break when that process ends: it removes its unfinished output and ends
// with 4, and the target stays as it was. The variable is taken away, so the programs this one starts do not see it.
static void watchBatchParent()
{
    wchar_t value[32];
    const DWORD n = GetEnvironmentVariableW(batch::BATCH_PARENT, value, 32);
    if (n == 0 || n >= 32)
        return;
    SetEnvironmentVariableW(batch::BATCH_PARENT, nullptr);
    const DWORD pid = wcstoul(value, nullptr, 10);
    const HANDLE parent = pid != 0 ? OpenProcess(SYNCHRONIZE, FALSE, pid) : nullptr;
    if (parent == nullptr)
    {
        // no such process: the batch was ended before this job looked for it, and the job stops at once
        if (pid != 0 && GetLastError() == ERROR_INVALID_PARAMETER)
            onConsoleEvent(CTRL_BREAK_EVENT);
        return;
    }
    std::thread(
        [parent]
        {
            WaitForSingleObject(parent, INFINITE);
            CloseHandle(parent);
            onConsoleEvent(CTRL_BREAK_EVENT);
        })
        .detach();
}
#else
// The same on Linux and macOS: the batch is the parent of the job, and when it ends, the job gets another parent. The
// job then asks itself to stop, as SIGTERM does; a stop under way already, as after Ctrl+C, which reaches the batch
// and its job alike, is left alone.
static void watchBatchParent()
{
    const char* value = std::getenv(batch::BATCH_PARENT_NAME);
    if (value == nullptr)
        return;
    const long pid = std::strtol(value, nullptr, 10);
    unsetenv(batch::BATCH_PARENT_NAME);
    if (pid <= 1)
        return;
    const auto stopNow = []
    {
        if (stopSignal() == 0)
            kill(getpid(), SIGTERM);
    };
    if (getppid() != static_cast<pid_t>(pid))
    {
        stopNow();  // the batch was ended before this job looked
        return;
    }
    std::thread(
        [pid, stopNow]
        {
            while (getppid() == static_cast<pid_t>(pid)) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            stopNow();
        })
        .detach();
}
#endif

// True when the job was stopped on request: the run then ends with ExitCode::Stopped. After Ctrl+C this does not
// come back.
static bool endBySignal()
{
    if (const int sig = stopSignal(); sig != 0)
    {
        // the program ends without its static objects: the sound it converted (audioConvert) is removed here
        audioConvert::removeMade();
        std::cout.flush();  // the signal ends the program without flushing, and a log in a file lost the last lines
        std::cerr.flush();
        diagReport::stopped(sig);
        if (stopOnRequest(sig))
            return true;
#ifdef _WIN32
        // Raised again, SIGINT ends the program with code 3 here; Ctrl+C ended it with STATUS_CONTROL_C_EXIT
        std::_Exit(static_cast<int>(0xC000013AU));
#else
        std::signal(sig, SIG_DFL);
        std::raise(sig);
#endif
    }
    return false;
}

static int runTsMuxer(int argc, char** argv);
static void installStopHandlers();

// ** --scan: THE SIZE OF THE OUTPUT, BEFORE ANYTHING IS WRITTEN. ** Whether a mux fits its disc, or the room left on a
// drive, was known when the output was written: hours for a film, and by then the room was taken. --scan runs the mux
// and writes nothing (dryRun, file_dry.cpp): the sources are read as in a real run, so every warning and every
// refusal of the run is said, and at the end the files the run would have written are listed with their sizes, which
// are those of the real run, as the same code counts them. An image is judged against the discs it may go on.
// The output is given as for the real run, and is not touched: the run is pointed at a name in the temp folder that
// is never made, so an output of that name that is there already is neither replaced nor removed.
static bool g_scan = false;
static std::string g_scanOutput;   // the output as given
static std::string g_scanScratch;  // the name the run is given in its place

static void printScanSummary()
{
    if (!g_scan)
        return;
    std::string scratch = g_scanScratch;
    std::replace(scratch.begin(), scratch.end(), '\\', '/');
    std::vector<std::pair<std::string, int64_t>> files;
    int64_t total = 0;
    bool disc = false;
    int64_t discBytes = 0, discSectorBytes = 0;  // what a disc holds of the files: the BDMV and CERTIFICATE folders
    for (auto [name, size] : dryRun::files())
    {
        if (size <= 0)
            continue;
        for (const char* sub : {"/BDMV/", "/CERTIFICATE/"})
            if (name.compare(0, scratch.size(), scratch) == 0 && name.compare(scratch.size(), strlen(sub), sub) == 0)
            {
                discBytes += size;
                discSectorBytes += static_cast<int64_t>(roundUp64(static_cast<uint64_t>(size), SECTOR_SIZE));
            }
        // shown under the name of the output as it was given; the parts of a split stand beside it
        const size_t folder = scratch.find_last_of('/');
        if (name.compare(0, scratch.size(), scratch) == 0 &&
            (name.size() == scratch.size() || name[scratch.size()] == '/'))
            name = g_scanOutput + name.substr(scratch.size());
        else if (folder != std::string::npos && name.compare(0, folder + 1, scratch, 0, folder + 1) == 0)
        {
            const size_t given = g_scanOutput.find_last_of("/\\");
            name = (given == std::string::npos ? std::string() : g_scanOutput.substr(0, given + 1)) +
                   name.substr(folder + 1);
        }
        disc |= name.find("/BDMV/") != std::string::npos || name.find("\\BDMV\\") != std::string::npos;
        total += size;
        files.emplace_back(name, size);
    }
    const auto gb = [](const int64_t bytes)
    {
        return bytes >= 1000000000 ? doubleToStr(static_cast<double>(bytes) / 1e9, 2) + " GB"
                                   : doubleToStr(static_cast<double>(bytes) / 1e6, 1) + " MB";
    };
    LTRACE(LT_INFO, 2, "");
    LTRACE(LT_INFO, 2, "Scan: nothing was written. The run would write:");
    std::stable_sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    static constexpr size_t SHOWN = 12;
    for (size_t i = 0; i < files.size() && i < SHOWN; ++i)
        LTRACE(LT_INFO, 2, "  " << files[i].second << " bytes  " << files[i].first);
    if (files.size() > SHOWN)
        LTRACE(LT_INFO, 2, "  and " << files.size() - SHOWN << " smaller files");
    LTRACE(LT_INFO, 2,
           "Scan: " << files.size() << (files.size() == 1 ? " file, " : " files, ") << total << " bytes (" << gb(total)
                    << ") in all.");
    if (jsonListing::active)
    {
        jsonListing::Value& scan = jsonListing::doc().object("scan");
        scan.text("output", g_scanOutput).number("bytes", total);
        jsonListing::Value& list = scan.list("files");
        for (const auto& [name, size] : files) list.addObject().text("name", name).number("bytes", size);
        scan.number("warnings", static_cast<int64_t>(traceWarnings::count()));
    }
    const std::string ext = strToLowerCase(extractFileExt(g_scanOutput));
    // The disc an image fits, and the layer changes of that disc the image reaches. For a disc folder the image is
    // reckoned (imageOfDiscFolder): a disc is burnt from an image, and the folder alone said nothing about the disc.
    const bool isImage = ext == "iso" && files.size() >= 1;
    if (isImage || (disc && discBytes > 0))
    {
        // the sectors a recordable disc of each size has for data
        static const std::pair<const char*, int64_t> DISCS[] = {{"25 GB", 12219392LL * 2048},
                                                                {"50 GB", 24438784LL * 2048},
                                                                {"100 GB", 48878592LL * 2048},
                                                                {"128 GB", 62500864LL * 2048}};
        const int64_t image =
            isImage ? files[0].second : imageOfDiscFolder(discBytes, discSectorBytes, g_scanExtraIsoBlocks);
        if (!isImage)
            LTRACE(LT_INFO, 2,
                   "Scan: these are the files of the disc. An image of them, with its file system, comes to about "
                       << image << " bytes (" << gb(image) << ").");
        const auto fits =
            std::find_if(std::begin(DISCS), std::end(DISCS), [image](const auto& d) { return image <= d.second; });
        if (fits == std::end(DISCS))
        {
            LTRACE(LT_INFO, 2, "Scan: the image is larger than a 128 GB disc, the largest there is.");
        }
        else
        {
            LTRACE(LT_INFO, 2,
                   "Scan: the image fits a " << fits->first << " disc (" << fits->second << " bytes), with "
                                             << (fits->second - image) / 1000000 << " MB free.");
            std::string warning, error;
            for (const int lbn : defaultLayerBreaks(fits->second, warning, error))
                if (static_cast<int64_t>(lbn) * SECTOR_SIZE < image)
                    LTRACE(LT_INFO, 2,
                           "Scan: the image reaches a layer change of that disc, at sector "
                               << lbn << " (" << gb(static_cast<int64_t>(lbn) * SECTOR_SIZE) << " into the image).");
        }
    }
    // what each video stream is made of (streamReport.h)
    std::vector<std::string> report = StreamReport::all();
    const std::vector<std::string> checks = ScanChecks::all();
    report.insert(report.end(), checks.begin(), checks.end());
    for (const std::string& text : report)
    {
        if (!text.empty() && text[0] != ' ')
            LTRACE(LT_INFO, 2, "");
        LTRACE(LT_INFO, 2, text);
    }
    if (!report.empty())
        LTRACE(LT_INFO, 2, "");
    // the warnings of the run, once more: they are what a scan is run for, and stand far up in a long log
    const size_t warnings = traceWarnings::count();
    if (warnings == 0)
        LTRACE(LT_INFO, 2, "Scan: no warnings.");
    else
    {
        const std::vector<std::string> lines = traceWarnings::kept();
        LTRACE(LT_INFO, 2,
               "Scan: " << warnings << (warnings == 1 ? " line" : " lines") << " of warnings"
                        << (lines.size() < warnings ? ", the first of them once more:" : ", once more:"));
        for (const std::string& line : lines) LTRACE(LT_INFO, 2, "  " << line);
    }
}

// ** A STOP ASKED FOR WHEN THE OUTPUT IS IN PLACE STOPS NOTHING. ** A request that came while the new output took the
// place of the old one was dropped without a word, and the run ended with 0; one that came later, while the last lines
// or the listings of the report were written, ended the program at once with 4, the report saying "Stopped", beside
// the complete output. 4 tells a script that the target is as it was, and it had been replaced. From the moment the
// output is in place, a request is said at the end of the run, which ends as done (0); after Ctrl+C the program then
// ends by the signal, as the shell expects, once the line and the report are written. A second Ctrl+C still ends it
// at once. A scan writes nothing, and is left as it was.
static bool g_outputInPlace = false;

static void markOutputInPlace()
{
    if (g_scan || g_outputInPlace)
        return;
    g_outputInPlace = true;
    setStopWatched(true);  // to the end of the run, so that a request is kept for sayStopTooLate
}

// The line of a request that came when the output was in place; true when it was Ctrl+C (endByCtrlC)
static bool sayStopTooLate()
{
    const int sig = stopSignal();
    if (!g_outputInPlace || sig == 0)
        return false;
    LTRACE(LT_INFO, 2,
           "The output was already in its place when the stop was asked for by " << stopSignalName(sig)
                                                                                 << ": it is complete and kept.");
    return !stopOnRequest(sig);
}

static void endByCtrlC()
{
    audioConvert::removeMade();  // as endBySignal: the program ends without its static objects
    std::cout.flush();
    std::cerr.flush();
#ifdef _WIN32
    std::_Exit(static_cast<int>(0xC000013AU));
#else
    std::signal(SIGINT, SIG_DFL);
    std::raise(SIGINT);
#endif
}

static int runProgram(int argc, char** argv);

int main(int argc, char** argv)
{
#ifdef _WIN32
    auto argvWide = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::string> argv_utf8;
    argv_utf8.reserve(static_cast<std::size_t>(argc));
    for (int i = 0; i < argc; ++i)
    {
        argv_utf8.emplace_back(toUtf8(argvWide[i]));
    }
    LocalFree(argvWide);
    std::vector<char*> argv_vec;
    argv_vec.reserve(argv_utf8.size());
    for (auto&& s : argv_utf8)
    {
        argv_vec.push_back(s.data());
    }
    argv = argv_vec.data();
#endif
    // ** --json ** (jsonListing.h): the listing of a source as one JSON document, and no line of text. Before
    // everything else, as from here on nothing but the document goes to the standard output; and around everything
    // else, so that the document is written on whatever way the run ends.
    if (!jsonListing::takeOption(argc, argv, TSMUXER_VERSION))
    {
        jsonListing::finish(ExitCode::Usage);
        return ExitCode::Usage;
    }
    if (!jsonListing::active)
        return runProgram(argc, argv);
    int exitCode = ExitCode::Internal;
    try
    {
        exitCode = runProgram(argc, argv);
    }
    catch (const VodCoreException& e)
    {
        jsonListing::fail(e.m_errStr);
        exitCode = ExitCode::of(e.m_errCode);
    }
    catch (const std::exception& e)
    {
        jsonListing::fail(e.what());
    }
    catch (...)
    {
        jsonListing::fail("Unknown exception");
    }
    jsonListing::finish(exitCode);
    return exitCode;
}

// Everything the program does, after its arguments are read as UTF-8 and --json is taken out of them
static int runProgram(int argc, char** argv)
{
    // ** --batch <job list> ** (batchRunner.h): the jobs of a list, each run as a process of its own, one after the
    // other. Nothing else is given beside it but --batch-stop-on-error: every other option belongs to a job, on its
    // line of the list.
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg != "--batch" && !strStartWith(arg, "--batch="))
            continue;
        LTRACE(LT_INFO, 2, "tsMuxeR version " TSMUXER_VERSION << ". github.com/teaching-droid/tsMuxer");
        std::string listFile = arg == "--batch" ? "" : unquoteStr(arg.substr(8));
        bool stopOnError = false;
        std::string wrong;
        for (int k = 1; k < argc; ++k)
        {
            const std::string other = argv[k];
            if (k == i)
                continue;
            if (other == "--batch-stop-on-error")
                stopOnError = true;
            else if (listFile.empty() && arg == "--batch" && k == i + 1)
                listFile = other;
            else if (wrong.empty())
                wrong = other;
        }
        if (listFile.empty() || !wrong.empty())
        {
            if (!wrong.empty())
                LTRACE(LT_ERROR, 2,
                       "Error: \"" << wrong
                                   << "\" cannot be given beside --batch. The options of a job go on its "
                                      "line of the job list.");
            LTRACE(LT_ERROR, 2,
                   "Usage: tsMuxeR --batch <job list> [--batch-stop-on-error]. The job list is a text file with the "
                   "arguments of one run on each line, for example: \"film.meta\" \"film.m2ts\"");
            return ExitCode::Usage;
        }
        return batch::run(listFile, stopOnError, argv[0]);
    }
    // --make-sample writes a report of its own, which goes into the zip: to the temp folder, unless --report names one
    const bool sampleRun =
        std::any_of(argv + 1, argv + argc, [](const char* a) { return std::strcmp(a, "--make-sample") == 0; });
    std::string sampleReport;
    bool ownReport = false;
    std::vector<char*> sampleArgs;
    std::string reportArg;
    if (sampleRun)
    {
        for (int i = 1; i < argc; ++i)
            if (strStartWith(argv[i], "--report="))
                sampleReport = unquoteStr(std::string(argv[i]).substr(9));
        if (sampleReport.empty())
        {
            sampleReport = utf8Path(
                tempFolder() / ("tsMuxeR_sample_report_" +
                                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".txt"));
            ownReport = true;
            reportArg = "--report=" + sampleReport;
            sampleArgs.assign(argv, argv + argc);
            sampleArgs.push_back(reportArg.data());
            sampleArgs.push_back(nullptr);
            argv = sampleArgs.data();
            ++argc;
        }
    }
    if (!diagReport::takeOptions(argc, argv))
        return ExitCode::Usage;
    // ** A PIPE IS NO SOURCE. ** A pipe or a device given as the source, in place of the meta file, was read to tell a
    // source from a meta file (isSourceNotMeta), and then by the listing and every look before the mux: it hung once
    // they had taken it all (4.0.0 too). It is refused before anything reads it, as one named on a meta line is
    // (METADemuxer::openFile). So is one given alone to be listed (tsMuxeR <name>), which the listing opened three or
    // four times, and a meta file that is a pipe (bash <(...)), which is read more than once as well.
    if (argc >= 2 && argv[1][0] != '-' && TSDemuxer::isStreamFile(unquoteStr(argv[1])))
    {
        LTRACE(LT_ERROR, 2,
               unquoteStr(argv[1]) << " is a pipe or a device: tsMuxeR reads a meta file or a source more than once. "
                                      "Save it to a file first.");
        return ExitCode::Usage;
    }
    if (const int code = diagReport::writeStart(argc, argv, isSourceNotMeta); code != ExitCode::Done)
        return code;
    if (sampleRun)
    {
        installStopHandlers();  // also the end of a batch that runs it (watchBatchParent)
        LTRACE(LT_INFO, 2, "tsMuxeR version " TSMUXER_VERSION << ". github.com/teaching-droid/tsMuxer");
        // a stop is looked at while the sample is cut and its zip written (sampleCutter.cpp, Target), and the run then
        // ends as a stopped mux does (endBySignal): what it made is removed (its copy of the source, the zip), and the
        // code is 4, or that of the system for Ctrl+C, as for a mux
        int code;
        {
            FinishWatch sampleWatch;
            code = withReadErrors(runMakeSample(argc, argv, sampleReport, ownReport));
            if (code == 0)
                markOutputInPlace();  // the zip is complete (see markOutputInPlace)
        }
        if (g_outputInPlace)
        {
            if (sayStopTooLate())
                endByCtrlC();
            return code;
        }
        return endBySignal() ? ExitCode::Stopped : code;
    }
    int exitCode = withReadErrors(runTsMuxer(argc, argv));
    if (exitCode == 0)
    {
        printScanSummary();
        // a scan that printed warnings says so with its exit code; a mux with warnings ends 0 as before
        if (g_scan && traceWarnings::count() > 0)
            exitCode = ExitCode::ScanWarnings;
    }
    // after the run, so that reading the sources again changes nothing the run says or writes
    writeReportListings();
    const bool ctrlC = exitCode == 0 && sayStopTooLate();  // (see markOutputInPlace)
    diagReport::close(exitCode);
    if (ctrlC)
        endByCtrlC();
    return exitCode;
}

// The ways a stop request reaches the program: Ctrl+C, SIGTERM, SIGHUP, Ctrl+Break and the end of the batch that runs
// it. The sample mode had none of them: a stop ended it where it stood, its zip and its copy of the source left behind.
static void installStopHandlers()
{
    // A signal the program was started with ignored, as a job in the background of a script is for Ctrl+C, stays so
#ifdef _WIN32
    for (const int sig : {SIGINT, SIGTERM})
#else
    for (const int sig : {SIGINT, SIGTERM, SIGHUP})  // SIGHUP stays ignored under nohup
#endif
        if (std::signal(sig, onStopSignal) == SIG_IGN)
            std::signal(sig, SIG_IGN);
#ifdef _WIN32
    // after the lines above, so that it is asked before the handler of the C runtime
    SetConsoleCtrlHandler(onConsoleEvent, TRUE);
#endif
    watchBatchParent();
}

static int runTsMuxer(int argc, char** argv)
{
    LISTLINE("tsMuxeR version " TSMUXER_VERSION << ". github.com/teaching-droid/tsMuxer");
    installStopHandlers();

    // ** --help SHOWS THE HELP WHEREVER IT STANDS. ** Alone it did; with a file before or after it, as in "tsMuxeR
    // --help film.mkv" or "tsMuxeR film.mkv --help", it was refused with "Unknown option --help. tsMuxeR --help lists
    // the options of the command line", a line that names the option it calls unknown as the one to use. A file of
    // that name is still a file.
    if (argc > 2)
        for (int i = 1; i < argc; ++i)
        {
            const std::string arg = strToLowerCase(argv[i]);
            std::error_code ec;
            if ((arg == "--help" || arg == "-h" || arg == "-?" || arg == "/?") &&
                !std::filesystem::exists(fsPath(argv[i]), ec))
            {
                showHelp();
                return 0;
            }
        }

    // Which form a language read out of a source is reported in. It has to work when LISTING a
    // file as well as when muxing one, and listing is invoked as "tsMuxeR <file>" with no meta
    // file to carry an option, so this is an argument rather than a MUXOPT entry.
    //
    // It is taken OUT of the list before anything below counts the arguments, because the modes
    // are chosen by how many there are: two means list, three means mux.
    // --languages=<list> (languageWanted): for a source in place of the meta file. Taken out of the list as well.
    for (int i = 1; i < argc;)
    {
        const std::string arg = argv[i];
        if (arg.compare(0, 12, "--languages=") != 0)
        {
            ++i;
            continue;
        }
        g_takeLanguages.clear();
        for (const std::string& entry : splitStr(unquoteStr(arg.substr(12)).c_str(), ','))
            if (const std::string e = strToLowerCase(trimStr(entry)); !e.empty())
                g_takeLanguages.push_back(e);
        for (int k = i; k + 1 < argc; ++k) argv[k] = argv[k + 1];
        --argc;
    }
    // --scan (printScanSummary): taken out of the list as well. It goes with a mux: a meta file or a source, and the
    // output.
    for (int i = 1; i < argc;)
    {
        if (std::string(argv[i]) != "--scan")
        {
            ++i;
            continue;
        }
        g_scan = true;
        traceWarnings::keep = true;
        StreamReport::wanted = true;
        StreamReport::counts = true;
        for (int k = i; k + 1 < argc; ++k) argv[k] = argv[k + 1];
        --argc;
    }
    std::string langCodesGiven;  // the value of an earlier --lang-codes: given twice, the last won without a word
    for (int i = 1; i < argc;)
    {
        const std::string arg = argv[i];
        if (arg.compare(0, 13, "--lang-codes=") != 0)
        {
            ++i;
            continue;
        }
        const std::string value = arg.substr(13);
        if (!langCodesGiven.empty())
            LTRACE(LT_WARN, 2,
                   "Warning: --lang-codes is given twice (" << langCodesGiven << " and " << value
                                                            << "). The last one is used; remove the other.");
        langCodesGiven = value;
        if (value == "source")
            setLangCodeStyle(LangCodeStyle::Source);
        else if (value == "bibliographic")
            setLangCodeStyle(LangCodeStyle::Bibliographic);
        else if (value == "terminological")
            setLangCodeStyle(LangCodeStyle::Terminological);
        else
        {
            // This loop runs BEFORE the try block further down, so a THROW here escaped main
            // altogether: the process died with 0xC0000409 and printed nothing but the version
            // banner, while the sentence written for exactly this case was never seen. Report it
            // here instead, the same way the handler at the end of main would have.
            LTRACE(LT_ERROR, 2,
                   "Unknown --lang-codes value \"" << value << "\". It takes source, terminological or bibliographic.");
            return ExitCode::Usage;
        }
        for (int j = i; j + 1 < argc; ++j) argv[j] = argv[j + 1];
        --argc;
    }
    // The same for --playlist-clips: a listing of a playlist gives the lengths and marks of the parts the mux takes,
    // and the window takes the chapters from it, so the listing has to know the choice too. A mux takes it from the
    // MUXOPT line of its meta file; a playlist in place of the meta file gets it on the line made for it.
    bool listPlaylistPlayed = PLAYLIST_CLIPS_PLAYED_BY_DEFAULT;
    for (int i = 1; i < argc;)
    {
        const std::string arg = argv[i];
        if (arg.compare(0, 17, "--playlist-clips=") != 0)
        {
            ++i;
            continue;
        }
        const std::string value = arg.substr(17);
        if (value != "played" && value != "whole")
        {
            LTRACE(LT_ERROR, 2, "Unknown --playlist-clips value \"" << value << "\". It takes played or whole.");
            return ExitCode::Usage;
        }
        listPlaylistPlayed = value == "played";
        for (int j = i; j + 1 < argc; ++j) argv[j] = argv[j + 1];
        --argc;
    }
    // after every option above is taken out of the list: a meta file or a source, and the output, are left
    if (g_scan)
    {
        if (argc != 3 || (argv[1][0] == '-' && argv[1][1] == '-'))
        {
            LTRACE(LT_ERROR, 2,
                   "--scan goes with a mux: tsMuxeR --scan <meta file or source> <output>. The output is named as for "
                   "the mux, and is not written.");
            return ExitCode::Usage;
        }
        g_scanOutput = unquoteStr(argv[2]);
        std::filesystem::path temp = tempFolder();
        if (temp.empty())
            temp = ".";
        const std::filesystem::path given = fsPath(g_scanOutput);
        const std::u8string scratch = (temp / ("tsMuxeR_scan_" + std::to_string(currentProcessId())) /
                                       (given.has_filename() ? given.filename() : given.parent_path().filename()))
                                          .u8string();
        g_scanScratch.assign(scratch.begin(), scratch.end());
        dryRun::enable();
        argv[2] = g_scanScratch.data();
    }
    int firstMplsOffset = 0;
    bool discNumbersGiven = false;  // --mplsOffset or --m2tsOffset is on the MUXOPT line
    int firstM2tsOffset = 0;
    int blankNum = 1900;
    bool insertBlankPL = false;
    // file.write(moBuffer, moLen);

    try
    {
        // Route on the mode alone, not on how many arguments came with it. At argc >= 4 a call
        // that left out the output path fell through to the ordinary muxing path, which tried to
        // open "--bdmv-to-iso" as a meta file and printed one character of the resulting exception
        // instead of saying what the mode expects.
        if (argc >= 2 && string(argv[1]) == "--bdmv-to-iso")
            return bdmvFolderToGuardedIso(argc, argv);
        // A Blu-ray or DVD disc folder or image given alone lists its titles (discTitles.h, dvdTitles.h);
        // --all-playlists and --min-title-length=<seconds> may come before it, and --show-title=<number or main> lists
        // the tracks of that title instead.
        static std::string titleSource;  // argv[1] for the listing of one title, below
        {
            bool all = false;
            double minSeconds = 120;
            bool titleOptions = false;
            std::string oneTitle;
            int a = 1;
            for (; a < argc - 1; ++a)
            {
                const string option = argv[a];
                if (option == "--all-playlists")
                    all = true;
                else if (strStartWith(option, "--min-title-length="))
                {
                    const string value = option.substr(19);
                    if (value.empty() || value.size() > 5 || value.find_first_not_of("0123456789") != string::npos)
                        THROW(ERR_USAGE, option << ": give the length in whole seconds, such as "
                                                   "--min-title-length=600.")
                    minSeconds = std::stod(value);
                }
                else if (strStartWith(option, "--show-title="))
                    oneTitle = option.substr(13);
                else
                    break;
                titleOptions = true;
            }
            if (a < argc - 1)
                refuseUnknownOption(argv[a]);
            if (a == argc - 1 && !oneTitle.empty())
            {
                g_listing = true;
                if (jsonListing::active)
                    jsonListing::doc().text("listing", "tracks");
                // One title: listed as its playlist, or as the first run of cells of the DVD title, as any source is.
                // The reason a title cannot be read is said as a sentence of its own, as on a meta line.
                try
                {
                    if (const string root = blurayDiscRoot(argv[a]); !root.empty())
                        titleSource = discTitlePlaylist(argv[a], oneTitle, minSeconds, all, true);
                    else if (const string videoTs = dvdVideoTs(argv[a]); !videoTs.empty())
                    {
                        std::vector<std::pair<int, std::string>> languages;
                        std::vector<double> chapters;
                        int discTitle = 0;
                        const string source = dvdTitleSource(videoTs, oneTitle, &languages, &chapters, false,
                                                             minSeconds, all, &discTitle, 1, true);
                        const std::vector<std::string> parts = splitQuotedStr(source.c_str(), '+');
                        titleSource = parts.empty() ? std::string() : unquoteStr(parts[0]);
                        // with --json the three lines below are members of the document, and are not written
                        std::ostream noLines(nullptr);
                        std::ostream& lines = jsonListing::active ? noLines : cout;
                        // by the disc's own number, which a meta line reads the same whatever options listed the titles
                        lines << "Source for a meta line: \"" << argv[a] << "\", dvd-title=" << discTitle << " ("
                              << source << ")" << endl;
                        if (!languages.empty())
                        {
                            lines << "Languages of the disc:";
                            for (const auto& [track, lang] : languages)
                            {
                                lines << " track " << track << " " << lang;
                                if (const string code = iso639FromBcp47(lang); !code.empty())
                                    dvdTitleLanguages[track] = applyLangCodeStyle(code);
                            }
                            lines << endl;
                        }
                        // A Matroska output takes them from the line; a disc's marks come only from this option
                        if (!chapters.empty())
                        {
                            lines << "Chapters of the title, for a disc: --custom-chapters=";
                            for (size_t i = 0; i < chapters.size(); ++i)
                                lines << (i ? ";" : "") << floatToTime(chapters[i]);
                            lines << endl;
                        }
                        if (jsonListing::active)
                        {
                            jsonListing::Value& d = jsonListing::doc();
                            d.number("dvdTitle", discTitle).text("metaSource", source);
                            for (const auto& [track, lang] : languages)
                                d.list("discLanguages").addObject().number("track", track).text("language", lang);
                            for (const double chapter : chapters) d.list("titleChapters").addSeconds(chapter);
                        }
                    }
                    else
                        THROW(ERR_SOURCE, argv[a]
                                              << " is no Blu-ray or DVD disc folder or image, so --show-title names no "
                                                 "title in it.")
                }
                catch (const std::runtime_error& e)
                {
                    THROW(dynamic_cast<const UsageError*>(&e) ? ERR_USAGE : ERR_SOURCE, e.what() << ".")
                }
                // --json: which title was asked for, and the file it is listed from
                if (jsonListing::active)
                    jsonListing::doc().text("title", oneTitle).text("titleSource", titleSource);
                argv[1] = titleSource.data();
                argc = 2;
                titleOptions = false;
            }
            if (a == argc - 1 && (titleOptions || argc == 2))
            {
                // the titles of a disc, also in the report (--report): printed here, past the lines LTRACE gives it
                const auto listTitles = [&](const std::string& titles)
                {
                    if (!jsonListing::active)
                        cout << titles;
                    if (diagReport::active)
                    {
                        diagReport::section(std::string("Titles of ") + argv[a]);
                        diagReport::text(titles);
                    }
                };
                // the picture of each title only here, in the listing: a mux and its report read no more than before
                if (const string root = blurayDiscRoot(argv[a]); !root.empty())
                {
                    if (jsonListing::active)
                        jsonListing::doc().text("listing", "titles");
                    g_listing = true;
                    DiscTitles titles = listDiscTitles(root, minSeconds, all);
                    addPictureLabels(titles, root);
                    if (jsonListing::active)
                        discTitlesToJson(titles, jsonListing::doc());
                    listTitles(describeDiscTitles(titles));
                    return 0;
                }
                if (const string videoTs = dvdVideoTs(argv[a]); !videoTs.empty())
                {
                    if (jsonListing::active)
                        jsonListing::doc().text("listing", "titles");
                    g_listing = true;
                    DvdTitles titles = listDvdTitles(videoTs, minSeconds, all);
                    addPictureLabels(titles);
                    if (jsonListing::active)
                        dvdTitlesToJson(titles, jsonListing::doc());
                    listTitles(describeDvdTitles(titles));
                    return 0;
                }
                if (titleOptions)
                    THROW(ERR_SOURCE, argv[a] << " is no Blu-ray or DVD disc folder or image. --all-playlists and "
                                                 "--min-title-length list the titles of one.")
            }
        }
        if (argc == 2)
        {
            string str = argv[1];
            // --help, -h and -? show the help a call without arguments shows. They were taken as the name of a file to
            // list, which printed the version line and nothing else.
            // In any case, as -H and --HELP were also taken for a file name; a name of blanks only names no file.
            const string lower = strToLowerCase(str);
            if (lower == "--help" || lower == "-h" || lower == "-?" || lower == "/?")
            {
                showHelp();
                return 0;
            }
            if (trimStr(str).empty())
            {
                showHelp();
                return ExitCode::Usage;
            }
            refuseUnknownOption(str);
            g_listing = true;
            if (jsonListing::active)
                jsonListing::doc().text("listing", "tracks");
            string fileExt = extractFileExt(str);
            fileExt = strToLowerCase(fileExt);
            if (fileExt == "mpls" || fileExt == "mpl")
            {
                bool shortExt = fileExt == "mpl";
                MPLSParser mplsParser;
                // A playlist that is not there, or cannot be read, printed the version line only, at exit 0, where a
                // missing clip says so: it is said here as for any file, and the exit is an error
                if (!mplsParser.parse(argv[1]))
                {
                    if (File file; !file.open(argv[1], File::ofRead))
                        THROW(ERR_FILE_NOT_FOUND, "Can't open file: " << str << openFailureReason(str))
                    THROW(ERR_SOURCE, "Can't parse play list file " << str
                                                                    << ": it is no Blu-ray playlist (MPLS), or "
                                                                       "it is damaged.")
                }
                string streamDir = getBlurayStreamDir(argv[1]);
                std::string mediaExt = shortExt ? ".MTS" : ".m2ts";
                std::string ssifExt = shortExt ? ".SIF" : ".ssif";
                bool mode3D = mplsParser.isDependStreamExist;
                bool switchToSsif = false;
                for (const std::string& clip : mplsParser.m_skippedClips)
                {
                    LISTLINE("Skipped clip: " << clip << mediaExt);
                    if (jsonListing::active)
                        jsonListing::doc().list("skippedClips").addText(clip + mediaExt);
                }
                mplsParser.reportLeftOut(argv[1], true);

                if (!mplsParser.m_playItems.empty())
                {
                    // The parser has already dropped any clip whose streams contradict the rest, so
                    // this is the first clip that fits the playlist. It may still carry fewer
                    // streams than the playlist declares, and those come from the later clips.
                    // ** A CLIP NAMED IN OTHER LETTERS IS FOUND. ** The clips were looked for under one spelling of
                    // their ending, .m2ts beside a .mpls. A disc copied with its names in capitals (00000.M2TS) has
                    // them under another, and where the file system tells the two apart the listing of its playlist
                    // ended with "Can't open stream", though a mux of the same playlist opens the clip
                    // (clipNameAsOnDisc). The name is taken as the disc has it.
                    const auto onDisc = [](const string& name)
                    {
                        if (fileExists(name))
                            return name;
                        const size_t dot = name.rfind('.');
                        const string other = METADemuxer::clipNameAsOnDisc(name.substr(0, dot + 1),
                                                                           strToLowerCase(name.substr(dot + 1)));
                        return fileExists(other) ? other : name;
                    };
                    MPLSPlayItem& item = mplsParser.m_playItems[0];
                    string itemName = onDisc(streamDir + item.fileName + mediaExt);
                    if (fileExists(itemName))
                    {
                        if (mode3D && !mplsParser.m_mvcFiles.empty())
                        {
                            string subItemName = onDisc(streamDir + mplsParser.m_mvcFiles[0] + mediaExt);
                            if (fileExists(subItemName))
                                detectStreamReader(subItemName.c_str(), &mplsParser, true);
                            else
                                switchToSsif = true;
                        }
                    }
                    else
                    {
                        switchToSsif = true;
                    }
                    if (switchToSsif)
                    {
                        string ssifName =
                            onDisc(streamDir + string("SSIF") + getDirSeparator() + item.fileName + ssifExt);
                        if (fileExists(ssifName))
                            itemName = ssifName;  // if m2ts file absent then swith to ssif
                    }
                    vector<LaterClip> laterClips;
                    const string clipInfoDir = streamDir + ".." + getDirSeparator() + "CLIPINF" + getDirSeparator();
                    for (size_t i = 1; i < mplsParser.m_playItems.size(); ++i)
                    {
                        const string& name = mplsParser.m_playItems[i].fileName;
                        string media = onDisc(streamDir + name + mediaExt);
                        if (!fileExists(media))
                            media = onDisc(streamDir + string("SSIF") + getDirSeparator() + name + ssifExt);
                        if (fileExists(media))
                            laterClips.push_back({media, onDisc(clipInfoDir + name + (shortExt ? ".CPI" : ".clpi")),
                                                  i == mplsParser.chosenStnItem()});
                    }
                    detectStreamReader(itemName.c_str(), &mplsParser, false, &laterClips,
                                       onDisc(clipInfoDir + item.fileName + (shortExt ? ".CPI" : ".clpi")));
                }
                // The lengths and marks of the play items, as the mux places them (the default of --playlist-clips)
                METADemuxer::cutPlayItems(mplsParser, argv[1], listPlaylistPlayed);

                size_t markIndex = 0;
                int64_t prevFileOffset = 0;
                // A clip of the playlist that is not there was listed with its duration and no word; the mux then
                // stops at it ("Can't open file"), so a window user learned it only there
                std::vector<std::string> missingClips;
                for (size_t i = 0; i < mplsParser.m_playItems.size(); i++)
                {
                    MPLSPlayItem& item = mplsParser.m_playItems[i];

                    string itemName;
                    if (mode3D)
                        itemName = streamDir + string("SSIF") + getDirSeparator() + item.fileName + ".ssif";
                    else
                        // Must not be streamDir.append(...): append MUTATES, and streamDir is
                        // shared across every play item, so each iteration permanently grew it and
                        // the printed name accumulated every previous clip. The GUI parses these
                        // lines into its playlist file list (tsmuxerwindow.cpp), so the wrong names
                        // were user visible. The 3D branch above already builds a temporary.
                        itemName = streamDir + item.fileName + mediaExt;  // 2d mode
                    // The name in the case the disc has, as the mux opens it (clipNameAsOnDisc)
                    if (!mode3D && !fileExists(itemName))
                        itemName =
                            METADemuxer::clipNameAsOnDisc(itemName.substr(0, itemName.size() - mediaExt.size() + 1),
                                                          strToLowerCase(mediaExt.substr(1)));

                    LISTLINE("");
                    LISTLINE("File #" << strPadLeft(int64ToStr(i), 5, '0') << " name=" << itemName);
                    // A 3D clip is read from its two .m2ts, as the mux reads it, and from the .ssif only when one of
                    // them is missing; a folder without the SSIF folder is complete
                    string missingName;
                    if (!mode3D)
                    {
                        if (!fileExists(itemName))
                            missingName = itemName;
                    }
                    else
                    {
                        const string ssifName = METADemuxer::clipNameAsOnDisc(
                            streamDir + string("SSIF") + getDirSeparator() + item.fileName + ".",
                            strToLowerCase(ssifExt.substr(1)));
                        if (!fileExists(ssifName))
                        {
                            const string lowerMediaExt = strToLowerCase(mediaExt.substr(1));
                            const string baseName =
                                METADemuxer::clipNameAsOnDisc(streamDir + item.fileName + ".", lowerMediaExt);
                            const string depName = i < mplsParser.m_mvcFiles.size() && !mplsParser.m_mvcFiles[i].empty()
                                                       ? METADemuxer::clipNameAsOnDisc(
                                                             streamDir + mplsParser.m_mvcFiles[i] + ".", lowerMediaExt)
                                                       : string();
                            if (!fileExists(baseName))
                                missingName = baseName;
                            else if (!depName.empty() && !fileExists(depName))
                                missingName = depName;
                        }
                    }
                    if (!missingName.empty() &&
                        std::find(missingClips.begin(), missingClips.end(), missingName) == missingClips.end())
                        missingClips.push_back(missingName);
                    LISTLINE("Duration: "
                             << floatToTime((mplsParser.m_playItems[i].OUT_time - mplsParser.m_playItems[i].IN_time) /
                                            (double)45000.0));
                    if (mplsParser.isDependStreamExist)
                    {
                        if (mplsParser.mvc_base_view_r)
                        {
                            LISTLINE("Base view: right-eye");
                        }
                        else
                        {
                            LISTLINE("Base view: left-eye");
                        }
                    }
                    if (!mplsParser.m_playItems.empty())
                        LISTLINE("start-time: " << mplsParser.m_playItems[0].IN_time);
                    int marksPerFile = 0;
                    std::vector<double> clipMarks;  // --json: the marks of this clip, on the timeline of the playlist
                    for (; markIndex < mplsParser.m_marks.size(); markIndex++)
                    {
                        PlayListMark& curMark = mplsParser.m_marks[markIndex];
                        if (static_cast<unsigned>(curMark.m_playItemID) > i)
                            break;
                        // a mark before what the playlist plays is left out, as the mux leaves it out (getChapters)
                        const int64_t time = static_cast<int64_t>(curMark.m_markTime) -
                                             mplsParser.m_playItems[i].IN_time + prevFileOffset;
                        if (time < 0)
                            continue;
                        if (jsonListing::active)
                        {
                            clipMarks.push_back(static_cast<double>(time) / 45000.0);
                            continue;
                        }
                        if (marksPerFile % 5 == 0)
                        {
                            if (marksPerFile > 0)
                                LTRACE(LT_INFO, 2, "");
                            LTRACE2(LT_INFO, "Marks: ")
                        }
                        marksPerFile++;
                        LTRACE2(LT_INFO, floatToTime((double)time / 45000.0) << " ")
                    }
                    if (marksPerFile > 0)
                        LTRACE(LT_INFO, 2, "");
                    // --json: the clip as an object of "clips": its file, what the playlist plays of it, its marks
                    if (jsonListing::active)
                    {
                        jsonListing::Value& d = jsonListing::doc();
                        if (mplsParser.isDependStreamExist)
                            d.text("baseView", mplsParser.mvc_base_view_r ? "right" : "left");
                        for (const double mark : clipMarks) d.list("chapters").addSeconds(mark);
                        jsonListing::Value& clip = d.list("clips").addObject();
                        clip.text("file", itemName);
                        clip.seconds("durationSeconds", (item.OUT_time - item.IN_time) / 45000.0);
                        clip.seconds("inSeconds", item.IN_time / 45000.0);
                        clip.seconds("outSeconds", item.OUT_time / 45000.0);
                        clip.seconds("startSeconds", static_cast<double>(prevFileOffset) / 45000.0);
                        // what the playlist plays in all, up to and with this clip
                        d.seconds("durationSeconds",
                                  static_cast<double>(prevFileOffset + item.OUT_time - item.IN_time) / 45000.0);
                        if (!missingName.empty())
                            clip.text("missingFile", missingName);
                        for (const double mark : clipMarks) clip.list("chapters").addSeconds(mark);
                    }
                    prevFileOffset += mplsParser.m_playItems[i].OUT_time - mplsParser.m_playItems[i].IN_time;
                }
                if (!missingClips.empty())
                {
                    LTRACE(LT_INFO, 2, "");
                    for (const std::string& clip : missingClips)
                        LTRACE(LT_WARN, 2,
                               "Warning: the clip " << clip
                                                    << " of this playlist does not exist, so a mux of the playlist "
                                                       "cannot read it. Copy the whole disc folder, or choose a "
                                                       "playlist whose clips are all there.");
                }
            }
            else
            {
                // A file that cannot be opened, missing or not readable, printed the version line only, at exit 0: a
                // script read "no tracks". It is said why, as the mux says it, and the exit is an error.
                File file;
                std::error_code ec;
                // A folder of discs, a box set copied disc by disc, said only that it is a folder: its discs are named,
                // each to be listed on its own
                if (const auto discs = discsInFolder(str); !discs.empty())
                {
                    if (jsonListing::active)
                    {
                        jsonListing::doc().text("listing", "discs");
                        for (const auto& [path, kind] : discs)
                            jsonListing::doc().list("discs").addObject().text("kind", kind).text("path", path);
                        return 0;
                    }
                    cout << str << " holds " << discs.size() << (discs.size() == 1 ? " disc" : " discs")
                         << ". List the titles of one with tsMuxeR <its path>:" << endl;
                    for (const auto& [path, kind] : discs) cout << "  " << kind << ": " << path << endl;
                    return 0;
                }
                if (const std::string hint = discSourceHint(str); !hint.empty())
                    THROW(ERR_FILE_NOT_FOUND, "Can't list " << str << ": " << hint << ".")
                if (std::filesystem::is_directory(fsPath(str), ec) || !file.open(argv[1], File::ofRead))
                    THROW(ERR_FILE_NOT_FOUND, "Can't open file: " << str << openFailureReason(str))
                file.close();
                refuseMetaListed(argv[1]);
                detectStreamReader(argv[1], nullptr, false);
            }
            cout << endl;
            return 0;
        }
        if (argc != 3)
        {
            /*
                        LTRACE(LT_INFO, 2, "Usage: ");
                        LTRACE(LT_INFO, 2, "For start muxing: " << "tsMuxeR <meta file name> <out file/dir name>");
                        LTRACE(LT_INFO, 2, "For detect stream params: " << "tsMuxeR <media file name>");
                        LTRACE(LT_INFO, 2, "For more information about meta file see readme.txt");
                        cout << endl;
            */
            showHelp();
            return ExitCode::Usage;
        }
        // Check the destination before anything reads it. It used to be checked further down,
        // after several things had already taken it apart.
        // ** A SCAN REFUSES WHAT THE MUX REFUSES BY THE OUTPUT'S PLACE. ** A scan writes under a name of its own
        // (g_scanScratch), and the output was checked by that name: a job whose output is one of its sources, whose
        // save-srt names the output, or whose demux would write over its source, was refused by the mux and said
        // "Scan: no warnings." by the scan. These checks take the output as given.
        const std::string outputGiven = g_scan ? g_scanOutput : unquoteStr(argv[2]);
        if (trimStr(outputGiven).empty())
        {
            LTRACE(LT_ERROR, 2, "No output file or folder was given. It is the second argument.");
            return ExitCode::Usage;
        }
        // ** AN OPTION IN THE OUTPUT'S PLACE IS SAID TO BE ONE. ** "tsMuxeR film.meta --blu-ray" made a demux folder
        // named --blu-ray and said "Demux complete.", at exit code 0. It is refused as an option in the place of the
        // meta file is; a file or folder of that name that is there is still the output.
        refuseUnknownOption(outputGiven);
        string fileExt = extractFileExt(argv[2]);
        fileExt = strToUpperCase(fileExt);
        auto startTime = std::chrono::steady_clock::now();

        int autoChapterLen = 0;
        vector<double> customChapterList;
        vector<AVChapter> chapterInfo;
        bool stereoMode = false;
        string isoDiskLabel;
        bool demuxAsked = false;
        // a source in place of the meta file: the meta file is made for this run, in the temp folder
        struct MadeMeta
        {
            std::string name;
            ~MadeMeta()
            {
                if (!name.empty())
                    deleteFile(name);
            }
        };
        static MadeMeta madeMeta;
        if (isSourceNotMeta(argv[1]))
        {
            const std::string text = metaFromSource(argv[1], unquoteStr(argv[2]), listPlaylistPlayed);
            madeMeta.name = utf8Path(
                tempFolder() / ("tsMuxeR_meta_" +
                                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".meta"));
            File out;
            if (!out.open(madeMeta.name.c_str(), File::ofWrite | File::ofForReal) ||
                out.write(text.data(), static_cast<uint32_t>(text.size())) != static_cast<int>(text.size()))
                THROW(ERR_OUTPUT, "The meta file for " << argv[1] << " cannot be written to the temp folder.")
            out.close();
            LTRACE(LT_INFO, 2, argv[1] << " is a source, not a meta file: it is muxed with this meta file.");
            for (const std::string& line : splitStr(text.c_str(), '\n'))
                if (!line.empty())
                    LTRACE(LT_INFO, 2, "  " << line);
            argv[1] = madeMeta.name.data();
        }
        refuseUnreadableMeta(argv[1]);
        DiskType dt =
            checkBluRayMux(argv[1], autoChapterLen, customChapterList, chapterInfo, firstMplsOffset, firstM2tsOffset,
                           insertBlankPL, blankNum, stereoMode, isoDiskLabel, demuxAsked, discNumbersGiven);
        // --demux asks for a folder of tracks whatever the output is named, as --help says: the name decided, so
        // --demux with a name ending .ts, .m2ts, .mts, .m2t, .mkv or .iso wrote that file instead. A disc
        // and a demux in one job cannot both be made.
        if (demuxAsked && dt != DiskType::NONE)
            THROW(ERR_USAGE, "The MUXOPT lines ask for both a demux and a disc. Give one of --demux and "
                                 << (dt == DiskType::AVCHD ? "--avchd" : "--blu-ray") << ".")
        std::string fileExt2 = unquoteStr(fileExt);
        // ** AN .iso OUTPUT IS A BLU-RAY IMAGE. ** The name of the output decides what is written, and an .iso is a
        // Blu-ray disc image, as the documentation lists it. Without --blu-ray or --avchd on the MUXOPT lines it was
        // written as a plain transport stream of 188 byte packets under the name of an image, which no player or
        // burning program reads, and nothing said so. It is muxed as --blu-ray asks, first on the first MUXOPT line,
        // and that is said. A UHD source still makes a UHD disc, as with --blu-ray.
        const bool isoAsBluRay = !demuxAsked && dt == DiskType::NONE && fileExt2 == "ISO";
        if (isoAsBluRay)
        {
            dt = DiskType::BLURAY;
            LTRACE(LT_INFO, 2,
                   "The output is an .iso, a Blu-ray disc image, and the MUXOPT lines name no disc: it is muxed as "
                   "with --blu-ray.");
        }
        // .mks (subtitles only) and .mk3d (stereoscopic) are Matroska files too: they went to a demux folder
        bool mkvMode = !demuxAsked && (fileExt2 == "MKV" || fileExt2 == "MKA" || fileExt2 == "MKS" ||
                                       fileExt2 == "MK3D" || fileExt2 == "WEBM");
        // .mts and .m2t are muxed as the muxer has always read them (setMuxFormat); they went to a demux folder, and
        // the job said it had finished
        bool muxMode =
            !demuxAsked && (fileExt2 == "M2TS" || fileExt2 == "MTS" || fileExt2 == "M2T" || fileExt2 == "TS" ||
                            fileExt2 == "SSIF" || fileExt2 == "ISO" || dt != DiskType::NONE);
        // An output named as a kind of file tsMuxeR does not write became a folder of demuxed tracks without a word:
        // movie.mp4 was a folder named movie.mp4, and the job said "Demux complete."
        if (!demuxAsked && !mkvMode && !muxMode)
            for (const char* kind :
                 {"MP4", "MOV", "M4V", "M4A", "MPG", "MPEG", "VOB", "AVI", "FLV", "OGG", "OGM", "WMV"})
                if (fileExt2 == kind)
                    THROW(ERR_USAGE, "tsMuxeR does not write ." << strToLowerCase(fileExt2)
                                                                << " files. Name the output .ts, .m2ts, .mkv or .iso, "
                                                                   "or add --demux to the MUXOPT line for a folder of "
                                                                   "tracks.")

        if (mkvMode)
        {
            KeepOldOutput keepOld;  // made first, so it is ended last: the muxers have closed their files by then
            MuxerManager muxerManager(readManager, matroskaMuxerFactory);
            const ReportTracks reportTracks(muxerManager);
            muxerManager.setMatroskaOutput(fileExt2 == "WEBM" ? 2 : 1);
            muxerManager.openMetaFile(argv[1]);
            warnMetaDirIgnored(muxerManager);

            string dstFile = unquoteStr(argv[2]);
            if (!isValidFileName(dstFile))
                throw UsageError(string("The output file name is empty or contains characters that "
                                        "cannot be used: \"") +
                                 dstFile + "\"");
            refuseSourceAsOutput(muxerManager, outputGiven);
            refuseSaveSrtClash(muxerManager, outputGiven, keepOld);

            if (muxerManager.getTrackCnt() == 0)
                THROW(ERR_USAGE, "No tracks selected")
            reportOptionsIgnored(muxerManager, autoChapterLen, false, false, false, fileExt2);
            if (g_scan)
                refuseUnwritablePlace(outputGiven, true, muxerManager.splitWritesParts(true));
            muxerManager.moveCutStartToKeyPicture();  // after the checks: it reads the sources up to the cut
            // Same list the Blu-ray path hands to createMPLSFile. checkBluRayMux() has already
            // parsed --custom-chapters out of the meta above, whatever the output format is.
            muxerManager.moveChaptersByCut(customChapterList, chapterInfo);
            if (!customChapterList.empty())
                muxerManager.setChapters(customChapterList);
            if (!chapterInfo.empty())
                muxerManager.setChapterInfo(chapterInfo);
            muxerManager.setFinishingNote(
                "Finishing the output: writing the index, closing the file and checking the tracks...");
            FinishWatch finishWatch;  // (see FinishWatch)
            muxerManager.doMux(keepOld.forFile(dstFile, muxerManager.sourceSize(), muxerManager.splitWritesParts(true)),
                               nullptr);

            checkSourceConsumed(muxerManager);
            checkReads(muxerManager, keepOld);
            try
            {
                checkSourcesCutOff(muxerManager);
            }
            catch (...)
            {
                keepOld.keepNewOutput();  // the error says the output holds what the file has
                throw;
            }
            checkEmptyTracks(muxerManager);
            stopBeforeCommit();
            keepOld.commit();
            markOutputInPlace();
            setSaveSrtJobSucceeded();
            reportJobComplete();
            LTRACE(LT_INFO, 2, "Mux successful complete");
            reportSplitWithoutParameterSets(muxerManager);
            reportLostData(muxerManager);
            reportEmptyTracks(muxerManager);
        }
        else if (muxMode)
        {
            KeepOldOutput keepOld;  // made first, so it is ended last: the image and the muxers are closed by then
            InnerOnlyFolder innerFolder;  // --inner-only on an ISO: the disc folder the image is made from
            BlurayHelper blurayHelper;

            MuxerManager muxerManager(readManager, tsMuxerFactory);
            const ReportTracks reportTracks(muxerManager);
            muxerManager.setAllowStereoMux(fileExt2 == "SSIF" || dt != DiskType::NONE);
            if (isoAsBluRay)
                muxerManager.setImpliedMuxOpt("--blu-ray");
            muxerManager.openMetaFile(argv[1]);
            DiscMeta discMeta;
            if (dt == DiskType::BLURAY)
                discMeta = discMetaForMux(muxerManager);
            else
                warnMetaDirIgnored(muxerManager);
            // output path - is checked for invalid characters on our platform
            string dstFile = unquoteStr(argv[2]);

            if (!isValidFileName(dstFile))
                throw UsageError(string("The output file name is empty or contains characters that "
                                        "cannot be used: \"") +
                                 dstFile + "\"");

            refuseSourceAsOutput(muxerManager, outputGiven, discMeta);
            refuseSaveSrtClash(muxerManager, outputGiven, keepOld);
            const string outputRoot = dstFile;  // the image or the disc folder, before dstFile names its first clip
            string innerImage;                  // --inner-only: the name step 2 writes the image to (KeepOldOutput)

            // ** BEFORE THE DESTINATION IS CREATED, NOT AFTER. ** This stood below the block that
            // creates the output image, so a meta that selects no tracks replaced an existing .iso
            // with a stub and then refused. The capacity guard just below already had this right.
            if (muxerManager.getTrackCnt() == 0)
                THROW(ERR_USAGE, "No tracks selected")
            // Refused when the muxer was set up, which an ISO image of the same name did not survive
            if (muxerManager.keepEditions())
                THROW(ERR_USAGE, "--keep-editions applies to a Matroska output (.mkv) only.")
            const bool innerIso = innerOnlyIsoAsked(muxerManager, dt, dstFile);
            // --inner-only makes the image in two steps, the second from the files the first wrote: a run that writes
            // nothing has none to lay out
            if (innerIso && g_scan)
                THROW(ERR_USAGE,
                      "--scan does not lay out an image of --inner-only, which is made from a disc folder "
                      "written first. Scan the job without --inner-only for the size of the disc.")
            // --cut-at-key reads the sources up to the cut, so after the checks above, and before the chapters,
            // the disc's marks and the size estimate take the cut
            muxerManager.moveCutStartToKeyPicture();
            // The Matroska branch above hands this list over because Matroska WRITES chapters. A
            // transport stream has nowhere to put them, so this branch never did, and the disc
            // path passes the same list separately to createMPLSFile.
            //
            // --split-chapters needs them here as well, because splitting happens in the muxer.
            // Handing them over changes nothing on its own: TSMuxer keeps the list and only looks
            // at it when that option is on. A source that carries its own chapters, a playlist or
            // a Matroska, is already covered by the fallback in preinitMux. A cut moves the --custom-chapters list,
            // with the times of --chapters-file, as it moves the source's own chapters, here for the split and for the
            // disc's playlist marks alike. A disc's marks come only from this list or --auto-chapters, not from the
            // source; the window writes the source's marks into --custom-chapters itself.
            muxerManager.moveChaptersByCut(customChapterList, chapterInfo);
            if (!customChapterList.empty())
                muxerManager.setChapters(customChapterList);
            if (dt != DiskType::NONE)
                refuseTooManyMarks(muxerManager, customChapterList);
            reportDvProfileIgnored(muxerManager, dt != DiskType::NONE ? "a disc" : "a transport stream");
            reportOptionsIgnored(muxerManager, autoChapterLen, dt != DiskType::NONE, false, false, std::string());
            if (!isV3() && dt == DiskType::BLURAY && muxerManager.getHevcFound())
            {
                LTRACE(LT_INFO, 2, "HEVC stream detected: changing Blu-Ray version to V3.");
                V3_flags |= HDMV_V3;
            }
            // A UHD disc (V3) has no 3D, so a 3D track written onto one gave a disc that players show in 2D,
            // with nothing said. The window ticks V3 from the last video added, so it is easily left on. The
            // 3D track wins: the disc is written as a Blu-ray 3D disc. With HEVC in the mux the disc has to
            // stay UHD, so that case is only reported.
            if (isV3() && dt == DiskType::BLURAY && muxerManager.getMvcFound())
            {
                if (!muxerManager.getHevcFound())
                {
                    LTRACE(LT_WARN, 2,
                           "Warning: --blu-ray-v3 is left out: the mux has 3D (MVC) video, and a UHD disc cannot "
                           "carry 3D, so the disc is written as a Blu-ray 3D disc.");
                    V3_flags &= ~HDMV_V3;
                }
                else
                    LTRACE(LT_WARN, 2,
                           "Warning: the mux has 3D (MVC) video and HEVC video. HEVC needs a UHD disc, and a UHD "
                           "disc cannot carry 3D, so players show this disc in 2D.");
            }

            if (dt != DiskType::NONE)
            {
                // Fit-to-disc guard (--disc-size): abort BEFORE the (multi-hour) mux if the image
                // won't fit the target disc, unless --allow-oversize downgrades it to a warning.
                const int64_t discLimit = muxerManager.getDiscSizeLimit();
                if (discLimit > 0)
                {
                    // muxedSourceSize() is the sum of source elementary-stream sizes the mux takes (a cut, the
                    // tracks of a transport stream that are taken); the muxed BD M2TS adds
                    // TS(188/184)+M2TS(192/188) framing, PSI/PCR/padding and UDF/BDMV overhead, so the
                    // real image runs ~5% larger. Compare that inflated estimate against the capacity.
                    // A constant bitrate pads with null packets up to its rate, and then the image is the rate
                    // times the length, however little the sources hold (paddedOutputSize). Not counted, a
                    // constant bitrate image half as big again as the disc was reported as fitting before the mux.
                    const int64_t estSize =
                        (std::max)(muxerManager.muxedSourceSize() / 100 * 105, muxerManager.paddedOutputSize());
                    if (muxerManager.paddedLengthUnknown())
                        LTRACE(LT_INFO, 2,
                               "Capacity guard: the sources do not state their length, so the null packets of the "
                               "constant bitrate are not in the estimate; the finished disc is measured after the "
                               "mux.");
                    const double estGb = estSize / 1e9;
                    const double capGb = discLimit / 1e9;
                    if (estSize > discLimit)
                    {
                        if (muxerManager.getAllowOversize())
                            LTRACE(LT_WARN, 2,
                                   "Capacity guard: estimated image ~"
                                       << estGb << " GB exceeds the " << capGb
                                       << " GB target disc; continuing due to --allow-oversize (it will NOT fit "
                                          "that disc).");
                        else
                            THROW(ERR_OUTPUT,
                                  "Capacity guard: estimated image ~"
                                      << estGb << " GB exceeds the " << capGb
                                      << " GB target disc. Lower the bitrate/duration, choose a larger --disc-size, "
                                         "or pass --allow-oversize to build it anyway. Aborted before muxing.");
                    }
                    else
                        LTRACE(LT_INFO, 2,
                               "Capacity guard: estimated image ~" << estGb << " GB fits the " << capGb
                                                                   << " GB target disc.");
                }
                muxerManager.checkTracksBeforeOutput();  // before the folders are made, as for a demux
                // an image is finished when it is written: its navigation cannot be added to it afterwards
                if (muxerManager.getNoNavigation() && strToUpperCase(extractFileExt(dstFile)) == "ISO")
                    THROW(ERR_USAGE,
                          "--no-navigation is for a disc folder, which another step can still add "
                          "index.bdmv and MovieObject.bdmv to. An image is written whole: mux to a "
                          "folder, and make the image from it with --bdmv-to-iso.")
                if (insertBlankPL && !stereoMode)
                    tryBlankStreamFolder();
                if (innerIso)
                {
                    // ** THE IMAGE IS TAKEN ON BEFORE STEP 1. ** The image was named for KeepOldOutput only at step 2,
                    // so an image held open by another program, and what an earlier run of the same number had left,
                    // refused the job only after the whole mux of step 1. They are refused now before it, as for an
                    // image muxed directly.
                    innerImage = keepOld.forFile(outputRoot, muxerManager.sourceSize(), false);
                    // Beside the image, named like the temporary outputs of KeepOldOutput. A folder of that name was
                    // left by an earlier job of a process with the same number: it went without a word, and one that
                    // could not be removed was written into. It goes first now, and is said; one that cannot be
                    // removed refuses the job (clearLeftoverFolder).
                    const std::filesystem::path out = fsPath(dstFile);
                    const std::u8string stem = out.stem().u8string();
                    const std::string name =
                        std::string(stem.begin(), stem.end()) + ".tsmuxer-inner-" + std::to_string(currentProcessId());
                    const std::filesystem::path folder =
                        (out.has_parent_path() ? out.parent_path() : std::filesystem::path(".")) /
                        std::filesystem::path(std::u8string(name.begin(), name.end()));
                    KeepOldOutput::clearLeftoverFolder(folder);  // before it is the job's, which a failed job removes
                    innerFolder.path = folder;
                    std::error_code ec;
                    const auto space = std::filesystem::space(
                        out.has_parent_path() ? out.parent_path() : std::filesystem::path("."), ec);
                    if (!ec && static_cast<int64_t>(space.available) < 2 * muxerManager.sourceSize())
                        LTRACE(
                            LT_WARN, 2,
                            "Warning: --inner-only writes the disc into a folder beside the image first, so the drive "
                            "needs room for both: about "
                                << space.available / 1000000 << " MB are free, and the two may need about "
                                << 2 * muxerManager.sourceSize() / 1000000 << " MB.");
                    LTRACE(LT_INFO, 2,
                           "--inner-only, step 1 of 2: the disc is muxed into the folder "
                               << innerFolder.str() << "; step 2 lays out the image from it.");
                    dstFile = innerFolder.str();
                }
                else
                {
                    const KeepOldOutput::DiscNumbers numbers{discNumbersGiven, firstMplsOffset, firstM2tsOffset,
                                                             insertBlankPL ? blankNum : -1};
                    if (g_scan && strToUpperCase(extractFileExt(dstFile)) != "ISO")
                        KeepOldOutput::refuseTakenNumbers(outputGiven, numbers);
                    if (g_scan)
                        refuseUnwritablePlace(outputGiven, strToUpperCase(extractFileExt(dstFile)) == "ISO");
                    dstFile = strToUpperCase(extractFileExt(dstFile)) == "ISO"
                                  ? keepOld.forFile(dstFile, muxerManager.sourceSize(), false)
                                  : keepOld.forDiscFolder(dstFile, muxerManager.sourceSize(), numbers);
                }
                // The guard of an --inner-only image is laid out in step 2, and the folder has no sectors for it.
                // A Blu-ray image gets a guard of 288 MB after each break and 18 MB before it when none is given: a
                // burnt dual-layer disc often reads badly at the layer change, and a player then stalls there. It
                // is only written when the data reaches the break, so a single layer image is the same as before.
                bool defaultGuard = !innerIso && dt == DiskType::BLURAY &&
                                    strToUpperCase(extractFileExt(outputRoot)) == "ISO" &&
                                    !muxerManager.getNoLayerBreakGuard() && muxerManager.getLayerBreakGuardMB() < 0 &&
                                    muxerManager.getLayerBreakGuardBeforeMB() < 0;
                // An image that would not fit the disc with that guard is muxed without it, with a warning, as
                // --bdmv-to-iso writes it. The size is not known while the guard is written, so it is decided here,
                // from the estimate of the capacity check above, the zones of each break it reaches, the UDF reserve
                // and one copy buffer. The disc is the one --disc-size names, else the one the breaks belong to.
                if (defaultGuard)
                {
                    std::string warning, error;
                    const std::vector<int> breaks =
                        !muxerManager.getLayerBreakLbns().empty()
                            ? muxerManager.getLayerBreakLbns()
                            : defaultLayerBreaks(muxerManager.getDiscSizeLimit(), warning, error);
                    if (error.empty() && !breaks.empty())
                    {
                        constexpr int64_t afterSectors =
                            static_cast<int64_t>(DEFAULT_GUARD_AFTER_MB) * 1024 * 1024 / 2048;
                        constexpr int64_t beforeSectors =
                            (std::min)(afterSectors, (std::max<int64_t>)(4 * 1024 * 1024 / 2048, afterSectors / 16));
                        constexpr int64_t reserveSectors = 8192 + 8192;
                        const int64_t estSize =
                            (std::max)(muxerManager.muxedSourceSize() / 100 * 105, muxerManager.paddedOutputSize());
                        const int64_t dataSectors = (estSize + 2047) / 2048 + reserveSectors;
                        const int64_t capacity = muxerManager.getDiscSizeLimit() > 0
                                                     ? muxerManager.getDiscSizeLimit() / 2048
                                                     : static_cast<int64_t>(breaks.back()) + breaks.front();
                        int64_t guardSectors = 0;
                        for (const int bp : breaks)
                            if (dataSectors > static_cast<int64_t>(bp) - beforeSectors)
                                guardSectors += beforeSectors + afterSectors;
                        if (guardSectors > 0 && dataSectors + guardSectors > capacity)
                        {
                            LTRACE(LT_WARN, 2,
                                   "Warning: the image does not fit the disc with the layer break guard, so it is "
                                   "written without it. A burnt dual-layer disc may then read badly at the layer "
                                   "change.");
                            defaultGuard = false;
                        }
                    }
                }
                if (!blurayHelper.open(dstFile, dt, muxerManager.sourceSize(), muxerManager.getExtraISOBlocks(),
                                       muxerManager.useReproducibleIsoHeader(),
                                       innerIso       ? -1
                                       : defaultGuard ? DEFAULT_GUARD_AFTER_MB
                                                      : muxerManager.getLayerBreakGuardMB(),
                                       innerIso ? std::vector<int>() : muxerManager.getLayerBreakLbns(),
                                       innerIso || defaultGuard ? -1 : muxerManager.getLayerBreakGuardBeforeMB(),
                                       muxerManager.getDiscSizeLimit(), defaultGuard))
                    throw OutputError(string("Can't create output file ") + dstFile);  // #74, as the other outputs
                blurayHelper.setVolumeLabel(isoDiskLabel);
                blurayHelper.createBluRayDirs();
                dstFile = blurayHelper.m2tsFileName(firstM2tsOffset);
            }
            else
            {
                if (g_scan)
                    refuseUnwritablePlace(outputGiven, true, muxerManager.splitWritesParts(false));
                dstFile = keepOld.forFile(dstFile, muxerManager.sourceSize(), muxerManager.splitWritesParts(false));
            }
            if (dt != DiskType::NONE)
                muxerManager.setFinishingNote(
                    std::string("Finishing the output: closing the clips, writing the clip information and the "
                                "playlists") +
                    (!innerIso && strToUpperCase(extractFileExt(outputRoot)) == "ISO" ? ", finishing the image" : "") +
                    " and checking the tracks...");
            else
                muxerManager.setFinishingNote(std::string("Finishing the output: closing the ") +
                                              (muxerManager.splitAsked() ? "files" : "file") +
                                              " and checking the tracks...");
            FinishWatch finishWatch;  // the clip files, the playlists and the image after the mux (see FinishWatch)
            muxerManager.doMux(dstFile, dt != DiskType::NONE ? &blurayHelper : nullptr);
            if (dt != DiskType::NONE)
            {
                if (muxerManager.getNoNavigation())
                    LTRACE(LT_INFO, 2,
                           "index.bdmv and MovieObject.bdmv are not written, as --no-navigation says. A player takes "
                           "the folder for a disc only when it has them.");
                else
                    blurayHelper.writeBluRayFiles(muxerManager, insertBlankPL, firstMplsOffset, blankNum, stereoMode,
                                                  keepOld.addsTitleTo());
                blurayHelper.writeDiscMeta(discMeta);
                auto mainMuxer = dynamic_cast<TSMuxer*>(muxerManager.getMainMuxer());
                auto subMuxer = dynamic_cast<TSMuxer*>(muxerManager.getSubMuxer());

                if (mainMuxer)
                    blurayHelper.createCLPIFile(mainMuxer, mainMuxer->getFirstFileNum(), true);
                if (subMuxer)
                {
                    blurayHelper.createCLPIFile(subMuxer, subMuxer->getFirstFileNum(), false);

                    IsoWriter* IsoWriter = blurayHelper.isoWriter();
                    if (IsoWriter)
                    {
                        for (size_t i = 0; i < mainMuxer->splitFileCnt(); ++i)
                        {
                            string file1 = mainMuxer->getFileNameByIdx(i);
                            string file2 = subMuxer->getFileNameByIdx(i);
                            int ssifNum = strToInt32(extractFileName(file1));
                            // The result is checked because it can now mean something. It used to be
                            // guarded by assertions, which a release build removes, so there was
                            // nothing to check; they refuse and say why instead. Carrying on past a
                            // refusal would finish with "Mux successful complete" and leave a
                            // zero-length .ssif in the image, which is a 3D disc that cannot play.
                            if (!file1.empty() && !file2.empty() &&
                                !IsoWriter->createInterleavedFile(file1, file2, blurayHelper.ssifFileName(ssifNum)))
                                throw OutputError(string("Can't build the interleaved 3D file ") +
                                                  blurayHelper.ssifFileName(ssifNum) +
                                                  ". The reason is above; the disc would not play in 3D.");
                        }
                    }
                }

                if (subMuxer)
                    mainMuxer->alignPTS(subMuxer);

                std::vector<double> chaptersAsGiven;
                muxerManager.takePlacedChapters(customChapterList, chaptersAsGiven);
                blurayHelper.createMPLSFile(mainMuxer, subMuxer, autoChapterLen, customChapterList, dt, firstMplsOffset,
                                            muxerManager.isMvcBaseViewR(), chaptersAsGiven);

                if (insertBlankPL && mainMuxer && !subMuxer)
                {
                    blankPlaylistClash(*mainMuxer, blankNum);
                    LTRACE(LT_INFO, 2, "Adding blank play list");
                    muxBlankPL(blurayHelper, mainMuxer->getPidList(), dt, blankNum);
                }
            }
            // An image is finished here, before success is reported: finishing can still refuse, when its metadata
            // area is full, and it used to happen in the destructor after "Mux successful complete", which ended the
            // program without a message.
            blurayHelper.close();
            checkSourceConsumed(muxerManager);
            checkReads(muxerManager, keepOld);
            try
            {
                checkSourcesCutOff(muxerManager);
            }
            catch (...)
            {
                keepOld.keepNewOutput();  // the error says the output holds what the file has
                throw;
            }
            checkEmptyTracks(muxerManager);
            if (innerIso)
            {
                // Step 2, with what the MUXOPT line gave: the disc's sectors and breaks, the label, the header, the
                // extra room. The video of a 3D disc is stored once, as a direct mux to an ISO has always stored it,
                // and the files are written in their disc order: the navigation files first, at the start of layer 0,
                // then the clips in the order of their numbers (the order they play on a disc muxed in one job).
                GuardedIsoOptions iso;
                iso.srcRoot = innerFolder.str();
                iso.outIso = innerImage;
                iso.layerBreakLbns = muxerManager.getLayerBreakLbns();
                iso.originalOrder = true;
                iso.discCapacitySectors = muxerManager.getDiscSizeLimit() / 2048;
                iso.singleCopy3d = true;
                iso.innerOnly = true;
                iso.allowOversize = muxerManager.getAllowOversize();
                iso.reproducibleHeader = muxerManager.useReproducibleIsoHeader();
                iso.extraIsoSpace = muxerManager.getExtraIsoSpaceGiven();
                iso.discLabel = isoDiskLabel;
                iso.keepTooBigImage = false;  // the folder is kept instead, see below
                iso.partOfMux = true;
                iso.tempName = keepOld.armed();
                LTRACE(LT_INFO, 2, "--inner-only, step 2 of 2: the image is laid out from the folder.");
                bool sizeRefused = false;
                if (buildGuardedIso(iso, &sizeRefused) != 0)
                {
                    if (sizeRefused)
                    {
                        innerFolder.keep = true;
                        keepInnerDisc(innerFolder, keptInnerDisc(outputRoot));
                        THROW(ERR_OUTPUT,
                              "The image is not kept, as it does not fit the disc. The disc it was made from "
                              "is kept as an ordinary Blu-ray folder in "
                                  << innerFolder.str()
                                  << ": an image can be made from it with BDMV folder to ISO "
                                     "(--bdmv-to-iso), for a larger disc say, without muxing again. For the same "
                                     "image as a mux gives, add "
                                  << sameImageOptions(muxerManager.getSubMuxer() != nullptr, !isoDiskLabel.empty(),
                                                      muxerManager.getExtraIsoSpaceGiven() != 0,
                                                      muxerManager.useReproducibleIsoHeader(),
                                                      !muxerManager.getLayerBreakLbns().empty())
                                  << ".")
                    }
                    // the folder goes with the job, so it is not named
                    THROW(ERR_OUTPUT, "The image could not be laid out from the muxed disc; the reason is above.")
                }
            }
            stopBeforeCommit();
            keepOld.commit();
            markOutputInPlace();
            setSaveSrtJobSucceeded();
            if (dt != DiskType::NONE)
            {
                g_scanExtraIsoBlocks = muxerManager.getExtraISOBlocks();
                reportFinishedDiscSize(outputRoot, muxerManager.getDiscSizeLimit(), muxerManager.getExtraISOBlocks());
            }
            if (dt != DiskType::NONE && strToUpperCase(extractFileExt(outputRoot)) == "ISO" &&
                muxerManager.getDiscSizeLimit() <= 0 && muxerManager.getLayerBreakLbns().empty())
                reportBd50Layout(outputRoot, "--disc-size=bd100", "--disc-size=32585728s");
            reportJobComplete();
            LTRACE(LT_INFO, 2, "Mux successful complete");
            reportSplitWithoutParameterSets(muxerManager);
            reportLostData(muxerManager);
            reportEmptyTracks(muxerManager);
            if (dt == DiskType::BLURAY)
                reportSingleLayerDvOnDisc(muxerManager);
            if (dt != DiskType::NONE)
                reportHlgOnDisc(muxerManager);
            if (dt != DiskType::NONE && strToUpperCase(extractFileExt(outputRoot)) == "ISO")
                noteKeptInnerDisc(outputRoot);
        }
        else
        {
            KeepOldOutput keepOld;  // made first, so it is ended last: the demux has closed its files by then
            MuxerManager sMuxer(readManager, singleFileMuxerFactory);
            const ReportTracks reportTracks(sMuxer);
            sMuxer.openMetaFile(argv[1]);
            warnMetaDirIgnored(sMuxer);
            reportDvProfileIgnored(sMuxer, "a demux");
            reportOptionsIgnored(sMuxer, autoChapterLen, false, true,
                                 !customChapterList.empty() || !chapterInfo.empty(), std::string());
            if (sMuxer.getTrackCnt() == 0)
                THROW(ERR_USAGE, "No tracks selected")

            // output path - is checked for invalid characters on our platform
            string dstFile = unquoteStr(argv[2]);

            if (!isValidFileName(dstFile))
                throw UsageError(string("The output file name is empty or contains characters that "
                                        "cannot be used: \"") +
                                 dstFile + "\"");

            sMuxer.checkTracksBeforeOutput();  // before the folder is made, so a refusal leaves nothing behind
            refuseSaveSrtClash(sMuxer, outputGiven, keepOld);
            // Refused when the muxer was set up, after the demux folder had been made, which was left empty
            if (sMuxer.keepEditions())
                THROW(ERR_USAGE, "--keep-editions applies to a Matroska output (.mkv) only.")
            sMuxer.setDemuxFolder(outputGiven);
            if (g_scan)
                refuseUnwritablePlace(outputGiven, false);
            sMuxer.moveCutStartToKeyPicture();  // after the checks: it reads the sources up to the cut
            const std::string demuxDir = keepOld.forDemuxFolder(dstFile, sMuxer.sourceSize());
            createDir(demuxDir, true);
            sMuxer.setFinishingNote("Finishing the demux: closing the track files and checking the tracks...");
            FinishWatch finishWatch;  // (see FinishWatch)
            sMuxer.doMux(demuxDir, nullptr);
            checkReads(sMuxer, keepOld);
            checkEmptyTracks(sMuxer);
            stopBeforeCommit();
            keepOld.commit();
            markOutputInPlace();
            setSaveSrtJobSucceeded();
            reportJobComplete();
            LTRACE(LT_INFO, 2, "Demux complete.");
            reportSplitWithoutParameterSets(sMuxer);
            reportLostData(sMuxer);
            reportEmptyTracks(sMuxer);
        }
        auto endTime = std::chrono::steady_clock::now();
        auto totalTime = endTime - startTime;
        auto seconds = std::chrono::duration_cast<std::chrono::seconds>(totalTime);
        auto minutes = std::chrono::duration_cast<std::chrono::minutes>(totalTime);
        if (muxMode || mkvMode)
        {
            LTRACE2(LT_INFO, "Muxing time: ")
        }
        else
            LTRACE2(LT_INFO, "Demuxing time: ")
        if (minutes.count() > 0)
        {
            LTRACE2(LT_INFO, minutes.count() << " min ")
            seconds -= minutes;
        }
        LTRACE(LT_INFO, 2, seconds.count() << " sec");

        return 0;
    }
    catch (runtime_error& e)
    {
        if (jsonListing::active)
            jsonListing::fail(e.what());
        else if (argc == 2)
            LTRACE2(LT_ERROR, "Error: ")
        // on a line of its own, as the other errors are: the shell prompt followed the text
        if (!jsonListing::active)
            LTRACE(LT_ERROR, 2, e.what());
        printRemovedOutputNotes();
        // a stop that was taken (by a conversion, which watches for it) and an error that came after it
        if (endBySignal())
            return ExitCode::Stopped;
        if (aboutOutput(e))
            return ExitCode::Output;
        return dynamic_cast<UsageError*>(&e) ? ExitCode::Usage : ExitCode::Source;
    }
    catch (VodCoreException& e)
    {
        if (jsonListing::active)
            jsonListing::fail(e.m_errStr);
        else if (argc == 2)
            LTRACE2(LT_ERROR, "Error: ")
        if (!jsonListing::active)
            LTRACE(LT_ERROR, 2, e.m_errStr.c_str());
        printRemovedOutputNotes();
        if (endBySignal())
            return ExitCode::Stopped;
        return ExitCode::of(e.m_errCode);
    }
    catch (BitStreamException& e)
    {
        if (jsonListing::active)
            jsonListing::fail(std::string("Bitstream exception ") + e.what() + EXCEPTION_ERR_MSG);
        else if (argc == 2)
            LTRACE2(LT_ERROR, "Error: ")
        if (!jsonListing::active)
            LTRACE(LT_ERROR, 2, "Bitstream exception " << e.what() << EXCEPTION_ERR_MSG);
        printRemovedOutputNotes();
        return ExitCode::Internal;
    }
    catch (...)
    {
        if (jsonListing::active)
            jsonListing::fail(std::string("Unknown exception") + EXCEPTION_ERR_MSG);
        else if (argc == 2)
            LTRACE2(LT_ERROR, "Error: ")
        if (!jsonListing::active)
            LTRACE(LT_ERROR, 2, "Unknown exception" << EXCEPTION_ERR_MSG);
        printRemovedOutputNotes();
        return ExitCode::Internal;
    }
}
