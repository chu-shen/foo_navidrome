#include "stdafx.h"
#include "NavidromeSdkGlue.h"
#include "NavidromePlaylistSync.h"
#include "NavidromeBrowserEnqueue.h"
#include "NavidromeAudioMuse.h"
#include "NavidromeLibraryPlatform.h"
#include "NavidromeDebugLog.h"
#include "NavidromeGuids.h"
#include "NavidromeDiagnostics.h"
#include "NavidromeTrackInput.h"
#include "SubsonicTypes.h"
#include "NavidromeSettings.h"
#include "LocalPaths.h"
#include "CueRange.h"
#include "NavidromeOfflineCache.h"
#include "NavidromeSmartFade.h"
#include <SDK/cfg_var.h>
#include <SDK/http_client.h>
#include <SDK/metadb.h>
#include <SDK/playlist.h>
#include <SDK/playable_location.h>
#include <SDK/playback_control.h>
#include <SDK/advconfig.h>
#include <SDK/contextmenu.h>
#include <SDK/album_art_helpers.h>
#include <SDK/threaded_process.h>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <SDK/menu.h>
#include <SDK/popup_message.h>
#include <SDK/initquit.h>
#include <SDK/coreversion.h>
#include <helpers/advconfig_impl.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <cstring>
#include <cstdlib>
#include <thread>
#include <SDK/play_callback.h>
#include "NavidromeBrowserModel.h"
#include "LyricsSidecar.h"

void navidrome::applyTrackInfo(const TrackURI& t, file_info& info) {
    for (const auto& f : trackMetaFields(t)) info.meta_add(f.first.c_str(), f.second.c_str());
    const double length = playableLength(t);
    if (length > 0) info.set_length(length);
    if (!t.suffix.empty()) info.info_set("codec", t.suffix.c_str());
    for (const auto& f : trackTechInfoFields(t.tags)) info.info_set(f.first.c_str(), f.second.c_str());
    if (t.rating > 0) info.meta_set(kRatingTag, pfc::format_int(t.rating));
    if (t.starred) info.meta_set(kStarredTag, "1");

    const ReplayGain& rg = t.tags.replayGain;
    if (!rg.empty()) {
        replaygain_info r;
        if (rg.hasTrackGain) r.m_track_gain = static_cast<float>(rg.trackGain);
        if (rg.hasAlbumGain) r.m_album_gain = static_cast<float>(rg.albumGain);
        if (rg.hasTrackPeak) r.m_track_peak = static_cast<float>(rg.trackPeak);
        if (rg.hasAlbumPeak) r.m_album_peak = static_cast<float>(rg.albumPeak);
        info.set_replaygain(r);
    }
}

bool navidrome::applyPlayStats(file_info& info, const PlayStats& plays) {
    const PlayStatsMeta want = playStatsMeta(plays);
    bool changed = false;
    auto put = [&](const char* field, const std::string& value) {
        const char* have = info.meta_get_count_by_name(field) > 0 ? info.meta_get(field, 0) : nullptr;
        if (value.empty()) {
            if (!have) return;
            info.meta_remove_field(field);
        } else {
            if (have && value == have) return;
            info.meta_set(field, value.c_str());
        }
        changed = true;
    };
    put(kPlayCountTag, want.playCount);
    put(kLastPlayedTag, want.lastPlayed);
    return changed;
}

namespace {

struct ServerTrackInfo {
    std::string path;
    std::string archiveMember;
    int cueTrack = 0;
    int64_t cueStartSample = 0;
    int64_t cueEndSample = 0;
};

std::mutex g_serverPathMutex;
std::unordered_map<std::string, ServerTrackInfo> g_serverPaths;
std::string g_serverPathsForUrl;
std::once_flag g_localGetSongWarned;

struct ServerTrackLookup {
    std::mutex              mutex;
    std::condition_variable cv;
    bool                    done = false;
    ServerTrackInfo         info;
};

std::unordered_map<std::string, std::shared_ptr<ServerTrackLookup>> g_serverPathLookups;

void finishServerTrackLookup(const std::string& id, const std::shared_ptr<ServerTrackLookup>& lookup,
                             const ServerTrackInfo& info, bool remember) {
    {
        std::lock_guard<std::mutex> lock(g_serverPathMutex);
        const auto it = g_serverPathLookups.find(id);
        if (it != g_serverPathLookups.end() && it->second == lookup) g_serverPathLookups.erase(it);
        if (remember) g_serverPaths[id] = info;
    }
    {
        std::lock_guard<std::mutex> lock(lookup->mutex);
        lookup->info = info;
        lookup->done = true;
    }
    lookup->cv.notify_all();
}

ServerTrackInfo serverTrackFor(const std::string& id) {
    const std::string serverUrl = navidrome::cfg_server_url.get().c_str();
    std::shared_ptr<ServerTrackLookup> lookup;
    bool owner = false;
    {
        std::lock_guard<std::mutex> lock(g_serverPathMutex);
        if (g_serverPathsForUrl != serverUrl) {
            g_serverPaths.clear();
            g_serverPathLookups.clear();
            g_serverPathsForUrl = serverUrl;
        }
        const auto cached = g_serverPaths.find(id);
        if (cached != g_serverPaths.end()) return cached->second;
        const auto running = g_serverPathLookups.find(id);
        if (running != g_serverPathLookups.end()) {
            lookup = running->second;
        } else {
            lookup = std::make_shared<ServerTrackLookup>();
            g_serverPathLookups[id] = lookup;
            owner = true;
        }
    }
    if (!owner) {
        std::unique_lock<std::mutex> lock(lookup->mutex);
        while (!lookup->done) lookup->cv.wait(lock);
        return lookup->info;
    }
    ServerTrackInfo info;
    bool remember = false;
    try {
        navidrome::Song song;
        std::string error;
        if (!navidrome::libraryClient().getSong(id, song, error)) {
            std::call_once(g_localGetSongWarned, [&error] {
                NAVIDROME_WARN("Input", "getSong failed for local playback, streaming instead (" + error + ")");
            });
        } else {
            info.path = song.path;
            if (navidrome::isAbsoluteServerPath(song.path)) {
                info.archiveMember = song.archiveMember;
                info.cueTrack = song.cueTrack;
                info.cueStartSample = song.cueStartSample;
                info.cueEndSample = song.cueEndSample;
                remember = true;
            }
        }
    } catch (...) {
        finishServerTrackLookup(id, lookup, info, false);
        throw;
    }
    finishServerTrackLookup(id, lookup, info, remember);
    return info;
}

bool usesWindowsPaths() {
#ifdef _WIN32
    return true;
#else
    return false;
#endif
}

std::string localFileName(const std::string& path) {
    const std::size_t separator = path.find_last_of("/\\");
    return separator == std::string::npos ? path : path.substr(separator + 1);
}

std::string lowerAscii(std::string text) {
    for (char& c : text)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return text;
}

// A track inside an archive is opened through foobar2000's archive filesystem, which only
// accepts the canonical form: unpack://<type>|<archive length>|<archive>|<member>.
std::string unpackPathFor(const std::string& archivePath, const std::string& member) {
    if (member.empty()) return archivePath;
    const std::size_t dot = archivePath.find_last_of('.');
    if (dot == std::string::npos) return archivePath;
    const std::string type = lowerAscii(archivePath.substr(dot + 1));
    if (type != "zip" && type != "rar" && type != "7z") return archivePath;
    return "unpack://" + type + "|" + std::to_string(archivePath.size()) + "|" + archivePath + "|" + member;
}

std::once_flag g_localNoMappings;
std::once_flag g_localNoPath;
std::once_flag g_localCueCachedNote;
std::mutex g_unmappedRootsMutex;
std::unordered_set<std::string> g_unmappedRoots;

bool firstUnmappedRoot(const std::string& root) {
    std::lock_guard<std::mutex> lock(g_unmappedRootsMutex);
    return g_unmappedRoots.insert(root).second;
}

enum class LocalPathStatus { Ok, NoRealPath, UnsafePath, Unmapped };

struct LocalPathLookup {
    LocalPathStatus status = LocalPathStatus::Unmapped;
    std::string     path;
    std::string     serverPath;
};

LocalPathLookup mappedLocalPath(const ServerTrackInfo& serverTrack,
                                const std::vector<navidrome::PathMapping>& mappings) {
    LocalPathLookup out;
    out.serverPath = serverTrack.path;
    if (!navidrome::isAbsoluteServerPath(out.serverPath)) {
        out.status = LocalPathStatus::NoRealPath;
        return out;
    }
    if (navidrome::hasParentSegment(out.serverPath) || navidrome::hasParentSegment(serverTrack.archiveMember)) {
        out.status = LocalPathStatus::UnsafePath;
        return out;
    }
    out.path = navidrome::mapMediaPath(out.serverPath, mappings, usesWindowsPaths());
    out.status = out.path.empty() ? LocalPathStatus::Unmapped : LocalPathStatus::Ok;
    return out;
}

bool localPlaybackRequested() {
    return navidrome::cfg_local_playback.get()
        && !navidrome::parsePathMappings(navidrome::cfg_local_paths.get().c_str()).empty();
}

}

void navidrome::TrackDecoder::open(const TrackURI& track, unsigned flags, abort_callback& abort) {
    m_track = track;
    m_flags = flags;
    m_seekByReopen = false;
    m_skipSeconds = 0.0;
    m_position = 0.0;
    m_cueActive = false;
    m_cueStart = 0.0;
    m_cueEnd = 0.0;
    m_cueLength = 0.0;
    m_rampIn = true;
    m_rampOut = true;
    m_mixOut = false;
    if (m_track.smartFade && smartFadeMixActive()) {
        if (const auto in = smartfade::transitions().incoming(m_track.id)) {
            NAVIDROME_LOG("Input", "id=" + m_track.id + " Smart Fade mix in from " + in->fromId
                          + " at " + std::to_string(in->toStart) + "s");
            m_track.clipStart = in->toStart;
            m_rampIn = false;
        }
    }
    const ServerTrackInfo serverTrack = localPlaybackRequested() ? serverTrackFor(m_track.id) : ServerTrackInfo{};
    const bool cueTrack = serverTrack.cueTrack > 0;
    if (cueTrack) {
        std::call_once(g_localCueCachedNote, [] {
            NAVIDROME_NOTE("Input", "local playback: CUE tracks skip the offline copy and stream when the local file is missing");
        });
    }
    if (cueTrack || !openCached(abort)) {
        if (!openLocal(abort)) {
            openAt(0.0, abort);
            if (!m_decoder->can_seek()) {
                m_seekByReopen = libraryCore().canSeekByTimeOffset();
                NAVIDROME_LOG("Input", std::string("stream not seekable; seek by timeOffset ")
                              + (m_seekByReopen ? "enabled (transcodeOffset)" : "unavailable"));
            }
        }
    }
    if (m_track.clipStart > 0.0) {
        NAVIDROME_LOG("Input", "id=" + m_track.id + " clip " + std::to_string(m_track.clipStart) + "s.."
                      + (m_track.clipEnd > 0.0 ? std::to_string(m_track.clipEnd) + "s" : std::string("end")));
        const double from = m_track.clipStart + m_cueStart;
        if (m_decoder->can_seek() || m_seekByReopen) seekAbsolute(from, abort);
        else { m_skipSeconds = from; m_position = from; }
    }
}

bool navidrome::TrackDecoder::openCached(abort_callback& abort) {
    const std::string cached = offlineCachedPath(m_track);
    if (cached.empty()) return false;
    const std::string path = "file://" + cached;
    try {
        service_ptr_t<input_decoder> decoder;
        input_entry::g_open_for_decoding(decoder, nullptr, path.c_str(), abort, true);
        if (decoder.is_empty()) throw exception_io_data();
        decoder->initialize(0, m_flags, abort);
        m_decoder = decoder;
        captureStreamInfo(abort);
    } catch (const exception_aborted&) {
        throw;
    } catch (const std::exception& e) {
        NAVIDROME_WARN("Input", "id=" + m_track.id + " offline copy unreadable (" + e.what() + "), streaming instead");
        return false;
    }
    NAVIDROME_LOG("Input", "id=" + m_track.id + " playing offline copy " + cached);
    return true;
}

bool navidrome::TrackDecoder::openLocal(abort_callback& abort) {
    if (!cfg_local_playback.get()) return false;
    const auto mappings = parsePathMappings(cfg_local_paths.get().c_str());
    if (mappings.empty()) {
        std::call_once(g_localNoMappings, [] {
            NAVIDROME_NOTE("Input", "local playback is on but has no path mappings; streaming");
        });
        return false;
    }
    const ServerTrackInfo serverTrack = serverTrackFor(m_track.id);
    const LocalPathLookup lookup = mappedLocalPath(serverTrack, mappings);
    if (lookup.status == LocalPathStatus::NoRealPath) {
        std::call_once(g_localNoPath, [&lookup] {
            NAVIDROME_WARN("Input", "local playback: the server sent no real path (\"" + lookup.serverPath
                           + "\"); turn on Report Real Path for this player in Navidrome. Streaming");
        });
        return false;
    }
    if (lookup.status == LocalPathStatus::UnsafePath) {
        NAVIDROME_WARN("Input", "id=" + m_track.id + " server path has a '..' segment, streaming instead");
        return false;
    }
    if (lookup.status == LocalPathStatus::Unmapped) {
        if (firstUnmappedRoot(serverPathRoot(lookup.serverPath)))
            NAVIDROME_WARN("Input", "local playback: no mapping for server paths under "
                           + serverPathRoot(lookup.serverPath) + " (e.g. " + lookup.serverPath + "); streaming them");
        return false;
    }
    const std::string localPath = lookup.path;
    // An archive member is played through the archive filesystem, so the client never has to
    // unpack anything and the server stays out of the audio path.
    const std::string openPath = unpackPathFor(localPath, serverTrack.archiveMember);
    try {
        service_ptr_t<input_decoder> decoder;
        input_entry::g_open_for_decoding(decoder, nullptr, openPath.c_str(), abort, true);
        if (decoder.is_empty()) throw exception_io_data();
        decoder->initialize(0, m_flags, abort);
        m_decoder = decoder;
        captureStreamInfo(abort);
        if (serverTrack.cueTrack > 0)
            applyLocalCueRange(serverTrack.cueStartSample, serverTrack.cueEndSample, abort);
    } catch (const exception_aborted&) {
        throw;
    } catch (const std::exception& e) {
        NAVIDROME_WARN("Input", "id=" + m_track.id + " local file unreadable (" + e.what()
                       + "), streaming instead: " + localFileName(localPath));
        return false;
    }
    if (!m_decoder->can_seek()) NAVIDROME_WARN("Input", "id=" + m_track.id + " local file is not seekable");
    NAVIDROME_LOG("Input", "id=" + m_track.id + " playing local file " + localFileName(localPath));
    return true;
}

void navidrome::TrackDecoder::applyLocalCueRange(int64_t startSample, int64_t endSample, abort_callback& abort) {
    int decoderRate = 0;
    for (const auto& kv : m_streamInfo)
        if (kv.first == "samplerate") decoderRate = std::atoi(kv.second.c_str());
    const int serverRate = m_track.tags.sampleRate;
    const int rate = serverRate > 0 ? serverRate : decoderRate;
    if (serverRate > 0 && decoderRate > 0 && serverRate != decoderRate) {
        NAVIDROME_WARN("Input", "id=" + m_track.id + " cue offsets assume " + std::to_string(serverRate)
                       + " Hz but the local file is " + std::to_string(decoderRate)
                       + " Hz; the mapped file may not be the one the server scanned");
    }
    const CueRange range = cueRangeFromSamples(startSample, endSample, rate);
    if (!range.valid) {
        NAVIDROME_WARN("Input", "id=" + m_track.id + " cue track " + std::to_string(startSample) + ".."
                       + std::to_string(endSample) + " samples has no usable range (samplerate="
                       + std::to_string(rate) + "), playing the whole file");
        return;
    }
    const bool seekable = m_decoder->can_seek();
    if (seekable) m_decoder->seek(range.start, abort);
    m_cueActive = true;
    m_cueStart = range.start;
    m_cueEnd = range.end;
    m_cueLength = m_cueEnd > 0.0 ? m_cueEnd - m_cueStart : m_track.duration;
    m_position = m_cueStart;
    if (!seekable) m_skipSeconds = m_cueStart;
    NAVIDROME_LOG("Input", "id=" + m_track.id + " local cue track " + std::to_string(startSample) + ".."
                  + std::to_string(endSample) + " samples = " + std::to_string(m_cueStart) + "s.."
                  + (m_cueEnd > 0.0 ? std::to_string(m_cueEnd) + "s" : std::string("end"))
                  + " at " + std::to_string(rate) + " Hz");
}

double navidrome::TrackDecoder::playableTrackLength() const {
    double length = playableLength(m_track);
    if (m_cueActive && m_cueLength > 0.0) {
        length = m_cueLength - m_track.clipStart;
        if (length < 0.0) length = 0.0;
    }
    return length;
}

void navidrome::TrackDecoder::openAt(double offsetSeconds, abort_callback& abort) {
    NAVIDROME_LOG("Input", "decode_initialize  id=" + m_track.id + " suffix=" + m_track.suffix
                  + (offsetSeconds > 0 ? " timeOffset=" + std::to_string(offsetSeconds) : std::string()));
    const std::string url = libraryCore().streamURL(m_track.id, m_track.coverArtId, offsetSeconds);
    if (url.empty()) {
        NAVIDROME_ERR("Input", "stream URL empty: not configured or id unknown");
        throw exception_io_data();
    }
    NAVIDROME_LOG("Input", "stream URL = " + dbg::scrubAuth(url));

    file::ptr httpFile;
    const auto headers = parseHeaderLines(cfg_custom_headers.get().c_str());
    if (!headers.empty()) {
        NAVIDROME_LOG("Input", "opening stream ourselves with "
                      + std::to_string(headers.size()) + " custom header(s)");
        http_request::ptr req = http_client::get()->create_request("GET");
        for (const auto& h : headers) req->add_header(h.c_str());
        httpFile = req->run(url.c_str(), abort);
    }

    const std::string effSuffix = effectiveStreamSuffix(cfg_stream_format.get().c_str(), m_track.suffix);
    std::string hint = url;
    if (httpFile.is_valid() && !effSuffix.empty()) hint = "track." + effSuffix;

    NAVIDROME_LOG("Input", "g_open_for_decoding  hint=" + dbg::scrubAuth(hint)
                  + (httpFile.is_valid() ? "  (own http file)" : "  (foobar opens url)"));
    service_ptr_t<input_decoder> decoder;
    try {
        input_entry::g_open_for_decoding(decoder, httpFile, hint.c_str(), abort, true);
        if (decoder.is_empty()) {
            NAVIDROME_ERR("Input", "g_open_for_decoding produced no decoder: unsupported/corrupt stream");
            throw exception_io_data();
        }
        decoder->initialize(0, m_flags, abort);
    } catch (const exception_io_not_found&) {
        brokenTrackRegistry().markBroken(m_track.id);
        NAVIDROME_WARN("Input", "id=" + m_track.id + " not found on server, marking broken for this session");
        throw;
    }
    m_decoder = decoder;
    captureStreamInfo(abort);
    NAVIDROME_LOG("Input", "decoder ready");
}

void navidrome::TrackDecoder::captureStreamInfo(abort_callback& abort) {
    m_streamInfo.clear();
    file_info_impl info;
    try {
        m_decoder->get_info(0, info, abort);
    } catch (const exception_aborted&) {
        throw;
    } catch (const std::exception& e) {
        NAVIDROME_WARN("Input", "id=" + m_track.id + " stream info unreadable (" + e.what() + ")");
        return;
    }
    for (const char* key : {"codec", "codec_profile", "encoding", "bitrate", "samplerate", "bitspersample", "channels"})
        if (const char* v = info.info_get(key)) m_streamInfo.emplace_back(key, v);
    m_streamInfoPending = !m_streamInfo.empty();
    NAVIDROME_LOG("Input", "id=" + m_track.id + " stream codec="
                  + (info.info_get("codec") ? info.info_get("codec") : "?") + " (catalog suffix=" + m_track.suffix + ")");
}

bool navidrome::TrackDecoder::run(audio_chunk& chunk, abort_callback& abort) {
    if (m_decoder.is_empty()) return false;
    while (m_decoder->run(chunk, abort)) {
        if (m_skipSeconds <= 0.0) return clipChunk(chunk);
        const double dur = chunk.get_duration();
        if (dur <= m_skipSeconds) { m_skipSeconds -= dur; continue; }
        const auto skip = static_cast<t_size>(m_skipSeconds * chunk.get_srate());
        m_skipSeconds = 0.0;
        chunk.skip_first_samples(skip);
        return clipChunk(chunk);
    }
    return false;
}

void navidrome::TrackDecoder::applyOutgoingMix() {
    if (m_mixOut || !m_track.smartFade || !smartFadeMixActive()) return;
    const auto out = smartfade::transitions().outgoing(m_track.id);
    if (!out) return;
    NAVIDROME_LOG("Input", "id=" + m_track.id + " Smart Fade mix out to " + out->toId
                  + ", ends at " + std::to_string(out->mixEnd()) + "s");
    m_track.clipEnd = out->mixEnd();
    m_rampOut = false;
    m_mixOut = true;
}

bool navidrome::TrackDecoder::clipChunk(audio_chunk& chunk) {
    applyOutgoingMix();
    const unsigned rate = chunk.get_srate();
    if (rate == 0) return true;
    const double start = m_position;
    const double trackTime = start - m_cueStart;
    double end = 0.0;
    if (m_track.clipEnd > 0.0) end = m_track.clipEnd;
    if (m_cueActive && m_cueEnd > 0.0) {
        const double cueEndTrack = m_cueEnd - m_cueStart;
        if (end == 0.0 || cueEndTrack < end) end = cueEndTrack;
    }
    const bool clipped = end > 0.0;
    if (clipped) {
        if (trackTime >= end) return false;
        const double room = (end - trackTime) * rate;
        if (room < static_cast<double>(chunk.get_sample_count()))
            chunk.set_sample_count(static_cast<t_size>(room));
    }
    const t_size frames = chunk.get_sample_count();
    const unsigned channels = chunk.get_channels();
    m_position = start + static_cast<double>(frames) / rate;
    if (!isClipped(m_track)) return clipped ? frames > 0 : true;
    const double trackEnd = trackTime + static_cast<double>(frames) / rate;
    if (clipGain(m_track, trackTime, m_rampIn, m_rampOut) >= 1.0 && clipGain(m_track, trackEnd, m_rampIn, m_rampOut) >= 1.0)
        return frames > 0;
    audio_sample* data = chunk.get_data();
    for (t_size f = 0; f < frames; ++f) {
        const auto gain = static_cast<audio_sample>(
            clipGain(m_track, trackTime + static_cast<double>(f) / rate, m_rampIn, m_rampOut));
        for (unsigned c = 0; c < channels; ++c) data[f * channels + c] *= gain;
    }
    return frames > 0;
}

void navidrome::TrackDecoder::seek(double seconds, abort_callback& abort) {
    seekAbsolute(seconds + m_track.clipStart + m_cueStart, abort);
}

void navidrome::TrackDecoder::seekAbsolute(double seconds, abort_callback& abort) {
    if (m_decoder.is_empty()) return;
    m_position = seconds;
    m_skipSeconds = 0.0;
    if (!m_seekByReopen) {
        NAVIDROME_LOG("Input", "seek to " + std::to_string(seconds) + "s (decoder)");
        m_decoder->seek(seconds, abort);
        return;
    }
    if (seconds < 0) seconds = 0;
    const double whole = static_cast<double>(static_cast<long long>(seconds));
    NAVIDROME_LOG("Input", "seek by reopening at timeOffset=" + std::to_string(static_cast<long long>(whole)));
    openAt(whole, abort);
    m_skipSeconds = seconds - whole;
}

bool navidrome::TrackDecoder::canSeek() {
    return m_decoder.is_valid() && (m_seekByReopen || m_decoder->can_seek());
}

bool navidrome::TrackDecoder::getDynamicInfo(file_info& out, double& delta) {
    bool changed = m_decoder.is_valid() && m_decoder->get_dynamic_info(out, delta);
    const double length = playableTrackLength();
    if ((m_cueActive || isClipped(m_track)) && length > 0.0 && out.get_length() != length) {
        out.set_length(length);
        changed = true;
    }
    if (m_streamInfoPending) {
        m_streamInfoPending = false;
        for (const auto& kv : m_streamInfo) {
            const char* cur = out.info_get(kv.first.c_str());
            if (cur != nullptr && kv.second == cur) continue;
            out.info_set(kv.first.c_str(), kv.second.c_str());
            changed = true;
        }
    }
    return changed;
}

bool navidrome::TrackDecoder::getDynamicInfoTrack(file_info& out, double& delta) {
    if (!m_decoder.is_valid() || !m_decoder->get_dynamic_info_track(out, delta)) return false;
    const double length = playableTrackLength();
    if ((isClipped(m_track) || m_cueActive || out.get_length() <= 0) && length > 0) out.set_length(length);
    return true;
}

void navidrome::TrackDecoder::onIdle(abort_callback& abort) {
    if (m_decoder.is_valid()) m_decoder->on_idle(abort);
}

void navidrome::seekWhenReady(double positionSeconds) {
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread([positionSeconds, done]() {
        for (int i = 0; i < 30 && !done->load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            fb2k::inMainThread([positionSeconds, done]() {
                if (done->load()) return;
                auto pc = playback_control::get();
                if (!pc->is_playing() || !pc->playback_can_seek()) return;
                done->store(true);
                NAVIDROME_LOG("UI", "resume: seeking to " + std::to_string(positionSeconds) + "s");
                pc->playback_seek(positionSeconds);
            });
        }
    }).detach();
}

namespace {

struct LyricsFetch {
    std::mutex              mutex;
    std::condition_variable cv;
    bool                    done = false;
};

constexpr int         kLyricsWaitMs    = 1000;
constexpr std::size_t kLyricsCacheSize = 256;

struct LyricsText {
    std::string text;
    std::string sidecarPath;
    int64_t     sidecarTime = 0;
};

std::mutex g_lyricsMutex;
std::unordered_map<std::string, LyricsText> g_lyricsText;
std::unordered_map<std::string, std::shared_ptr<LyricsFetch>> g_lyricsFetches;
std::string g_lyricsForUrl;

std::string readLyricsFileBytes(const std::string& path) {
    std::ifstream in(navidrome::offline::fsPath(path), std::ios::binary);
    if (!in) return {};
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size <= 0 || size > static_cast<std::streamoff>(navidrome::kLyricsTextLimit * 2 + 4)) return {};
    in.seekg(0, std::ios::beg);
    if (!in) return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

int64_t lyricsFileTime(const std::string& path) {
    try {
        return std::filesystem::last_write_time(navidrome::offline::fsPath(path)).time_since_epoch().count();
    } catch (...) {
        return 0;
    }
}

navidrome::LyricsSidecarHit sidecarLyrics(const std::string& id) {
    const auto mappings = navidrome::parsePathMappings(navidrome::cfg_local_paths.get().c_str());
    if (mappings.empty()) return {};
    const LocalPathLookup lookup = mappedLocalPath(serverTrackFor(id), mappings);
    if (lookup.status != LocalPathStatus::Ok) return {};
    return navidrome::readLyricsSidecar(lookup.path, readLyricsFileBytes);
}

bool lyricsTextUnchanged(const LyricsText& text) {
    if (text.sidecarPath.empty()) return true;
    return lyricsFileTime(text.sidecarPath) == text.sidecarTime;
}

void storeLyricsText(const std::string& id, const LyricsText& text) {
    std::lock_guard<std::mutex> lock(g_lyricsMutex);
    const auto existing = g_lyricsText.find(id);
    if (existing != g_lyricsText.end()) {
        existing->second = text;
        return;
    }
    if (g_lyricsText.size() >= kLyricsCacheSize) g_lyricsText.erase(g_lyricsText.begin());
    g_lyricsText.emplace(id, text);
}

void runLyricsFetch(const navidrome::TrackURI& track, const std::shared_ptr<LyricsFetch>& fetch) {
    navidrome::dbg::runGuarded("Lyrics", "lyrics fetch", [&] {
        const std::string serverUrl = navidrome::cfg_server_url.get().c_str();
        struct Finish {
            std::string                  id;
            std::shared_ptr<LyricsFetch> fetch;
            ~Finish() {
                {
                    std::lock_guard<std::mutex> lock(g_lyricsMutex);
                    g_lyricsFetches.erase(id);
                }
                {
                    std::lock_guard<std::mutex> lock(fetch->mutex);
                    fetch->done = true;
                }
                fetch->cv.notify_all();
            }
        } finish{ track.id, fetch };

        LyricsText text;
        bool resolved = false;
        const navidrome::LyricsSidecarHit hit = sidecarLyrics(track.id);
        if (!hit.text.empty()) {
            text.text = hit.text;
            text.sidecarPath = hit.path;
            text.sidecarTime = lyricsFileTime(hit.path);
            resolved = true;
            NAVIDROME_LOG("Lyrics", "id=" + track.id + " sidecar " + localFileName(hit.path)
                          + " bytes=" + std::to_string(text.text.size()));
        } else {
            std::string error;
            const navidrome::Lyrics lyrics = navidrome::lyricsForTrackURI(
                navidrome::libraryClient(), navidrome::buildTrackURI(track), error, true);
            text.text = navidrome::formatLyricsLRC(
                lyrics, track.duration > 0.0 ? static_cast<long long>(track.duration * 1000.0) : -1);
            resolved = error.empty();
            NAVIDROME_LOG("Lyrics", "id=" + track.id
                          + (resolved ? (text.text.empty() ? std::string(" none") : std::string(" server"))
                                      : " failed (" + error + ")")
                          + " bytes=" + std::to_string(text.text.size()));
        }
        if (resolved && navidrome::cfg_server_url.get().c_str() == serverUrl) storeLyricsText(track.id, text);
    });
}

std::string lyricsTextForTrack(const navidrome::TrackURI& track, int waitMs, abort_callback* abort) {
    if (track.id.empty()) return {};
    const std::string serverUrl = navidrome::cfg_server_url.get().c_str();
    {
        std::lock_guard<std::mutex> lock(g_lyricsMutex);
        if (g_lyricsForUrl != serverUrl) {
            g_lyricsForUrl = serverUrl;
            g_lyricsText.clear();
        }
    }
    LyricsText cached;
    bool haveCached = false;
    {
        std::lock_guard<std::mutex> lock(g_lyricsMutex);
        const auto it = g_lyricsText.find(track.id);
        if (it != g_lyricsText.end()) {
            cached = it->second;
            haveCached = true;
        }
    }
    if (haveCached && lyricsTextUnchanged(cached)) return cached.text;
    if (haveCached) {
        std::lock_guard<std::mutex> lock(g_lyricsMutex);
        const auto it = g_lyricsText.find(track.id);
        if (it != g_lyricsText.end() && it->second.sidecarPath == cached.sidecarPath
            && it->second.sidecarTime == cached.sidecarTime)
            g_lyricsText.erase(it);
    }
    std::shared_ptr<LyricsFetch> fetch;
    bool start = false;
    {
        std::lock_guard<std::mutex> lock(g_lyricsMutex);
        const auto running = g_lyricsFetches.find(track.id);
        if (running != g_lyricsFetches.end()) {
            fetch = running->second;
        } else {
            fetch = std::make_shared<LyricsFetch>();
            g_lyricsFetches[track.id] = fetch;
            start = true;
        }
    }
    if (start) std::thread(runLyricsFetch, track, fetch).detach();
    if (waitMs > 0) {
        std::unique_lock<std::mutex> lock(fetch->mutex);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitMs);
        while (!fetch->done) {
            if (abort != nullptr && abort->is_aborting()) break;
            const auto slice = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
            const auto until = (std::min)(deadline, slice);
            if (fetch->cv.wait_until(lock, until) == std::cv_status::timeout
                && std::chrono::steady_clock::now() >= deadline)
                break;
        }
    }
    std::lock_guard<std::mutex> lock(g_lyricsMutex);
    const auto it = g_lyricsText.find(track.id);
    return it == g_lyricsText.end() ? std::string() : it->second.text;
}

}

void navidrome::applyLyricsMeta(const TrackURI& track, file_info& info, bool enabled, abort_callback& abort) {
    const std::string text = enabled ? lyricsTextForTrack(track, kLyricsWaitMs, &abort) : std::string();
    if (text.empty()) {
        info.meta_remove_field("SYNCEDLYRICS");
        info.meta_remove_field("LYRICS");
        return;
    }
    const bool synced = lyricsTextHasTimestamps(text);
    info.meta_set(synced ? "SYNCEDLYRICS" : "LYRICS", text.c_str());
    info.meta_remove_field(synced ? "LYRICS" : "SYNCEDLYRICS");
}
