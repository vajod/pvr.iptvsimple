/*
 *  Copyright (C) 2005-2026 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#include "HlsBuffer.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <sstream>

using namespace iptvsimple;
using namespace std::chrono_literals;

namespace
{
constexpr size_t TS_PACKET_SIZE = 188;
constexpr char TS_SYNC_BYTE = 0x47;
constexpr unsigned int MAX_ATTEMPTS = 8;
constexpr unsigned int MAX_ATTEMPTS_EXPIRED = 2;
constexpr size_t MAX_RACING_DOWNLOADS = 3;
constexpr auto NO_PROGRESS_TIME = 4s;

// Kodi's player holds up to 8 seconds, so a shorter gap in delivery need not be visible.
constexpr auto PLAYER_QUEUE_TIME = 8s;
// After a visible stall collect this much, to have one pause rather than a series of them.
constexpr double REBUFFER_SECS = 15.0;

bool StartsWith(const std::string& text, const char* prefix)
{
  return text.compare(0, std::strlen(prefix), prefix) == 0;
}

std::string WithoutQuery(const std::string& url)
{
  return url.substr(0, url.find_first_of("?#"));
}

bool IsTransportStreamUrl(const std::string& url)
{
  const std::string path = WithoutQuery(url);
  return path.size() > 3 && path.compare(path.size() - 3, 3, ".ts") == 0;
}
} // unnamed namespace

std::string HlsBuffer::ResolveUrl(const std::string& baseUrl, const std::string& reference)
{
  const size_t referenceScheme = reference.find("://");
  if (referenceScheme != std::string::npos && referenceScheme < reference.find_first_of("/?#"))
    return reference;

  const std::string base = WithoutQuery(baseUrl);
  const size_t scheme = base.find("://");
  if (scheme == std::string::npos)
    return reference;

  if (StartsWith(reference, "//"))
    return base.substr(0, scheme + 1) + reference;

  const size_t pathStart = base.find('/', scheme + 3);
  const std::string origin = base.substr(0, pathStart);
  if (StartsWith(reference, "/"))
    return origin + reference;
  if (pathStart == std::string::npos)
    return origin + "/" + reference;
  return base.substr(0, base.rfind('/') + 1) + reference;
}

HlsBuffer::Playlist HlsBuffer::ParsePlaylist(const std::string& text, const std::string& baseUrl)
{
  Playlist playlist;
  std::istringstream stream(text);
  std::string line;
  int64_t sequence = 0;
  double duration = 0.0;
  bool isPlaylist = false;
  bool usesUnsupportedFeature = false;

  while (std::getline(stream, line))
  {
    line.erase(line.find_last_not_of(" \t\r\n") + 1);
    if (!isPlaylist && StartsWith(line, "\xEF\xBB\xBF"))
      line.erase(0, 3);
    if (line.empty())
      continue;

    if (line[0] != '#')
    {
      const std::string url = ResolveUrl(baseUrl, line);
      if (!IsTransportStreamUrl(url))
        usesUnsupportedFeature = true;
      playlist.segments.push_back(
          {sequence++, duration > 0.0 ? duration : playlist.targetDuration, url});
      duration = 0.0;
    }
    else if (StartsWith(line, "#EXTM3U"))
      isPlaylist = true;
    else if (StartsWith(line, "#EXTINF:"))
      duration = std::atof(line.c_str() + 8);
    else if (StartsWith(line, "#EXT-X-MEDIA-SEQUENCE:"))
      sequence = std::strtoll(line.c_str() + 22, nullptr, 10);
    else if (StartsWith(line, "#EXT-X-TARGETDURATION:"))
      playlist.targetDuration = std::max(1.0, std::atof(line.c_str() + 22));
    else if (StartsWith(line, "#EXT-X-ENDLIST"))
      playlist.ended = true;
    else if (StartsWith(line, "#EXT-X-KEY:"))
      usesUnsupportedFeature |= line.find("METHOD=NONE") == std::string::npos;
    else if (StartsWith(line, "#EXT-X-MAP:") || StartsWith(line, "#EXT-X-BYTERANGE:") ||
             StartsWith(line, "#EXT-X-STREAM-INF:"))
      usesUnsupportedFeature = true;
  }

  playlist.supported = isPlaylist && !usesUnsupportedFeature && !playlist.segments.empty();
  return playlist;
}

HlsBuffer::HlsBuffer(const std::string& url,
                     const Playlist& initialPlaylist,
                     const Options& options,
                     Fetch fetch,
                     Log log)
  : m_url(url), m_options(options), m_fetch(std::move(fetch)), m_log(std::move(log))
{
  m_requiredSecs = std::max(1, m_options.startSecs);
  Merge(initialPlaylist);

  m_threads.emplace_back([this] { PlaylistLoop(); });
  for (int i = 0; i < std::max(1, m_options.connections); ++i)
    m_threads.emplace_back([this] { DownloadLoop(false); });
  // All regular connections can be stuck at once, so one more is reserved for that case
  m_threads.emplace_back([this] { DownloadLoop(true); });
}

HlsBuffer::~HlsBuffer()
{
  Stop();
  for (auto& thread : m_threads)
    thread.join();
}

void HlsBuffer::Stop()
{
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_abort = true;
    if (m_playlistTransfer)
      m_playlistTransfer->abort = true;
    for (auto& segment : m_segments)
    {
      for (auto& piece : segment.pieces)
        EndDownloads(piece);
    }
  }
  m_dataReady.notify_all();
  m_workReady.notify_all();
}

HlsBuffer::Segment* HlsBuffer::Find(int64_t sequence)
{
  for (auto& segment : m_segments)
  {
    if (segment.info.sequence == sequence)
      return &segment;
  }
  return nullptr;
}

bool HlsBuffer::Merge(const Playlist& playlist)
{
  if (playlist.segments.empty())
    return false;

  const auto& available = playlist.segments;
  const int64_t count = static_cast<int64_t>(available.size());
  const int64_t last = available.back().sequence;

  m_targetDuration = playlist.targetDuration;

  if (m_nextSequence >= 0 && last + 2 * count < m_nextSequence)
  {
    // Far more than a stale copy from another server: numbering has restarted.
    m_log(LogLevel::WARNING, "Playlist numbering restarted, continuing from the new position");
    for (auto& segment : m_segments)
    {
      if (segment.state == State::PENDING)
        Skip(segment);
      // Old and new numbers must not be confused with each other
      segment.info.sequence = -1 - segment.info.sequence;
    }
    m_nextSequence = -1;
  }

  if (m_nextSequence < 0)
  {
    size_t start = available.size();
    double behindLive = 0.0;
    while (start > 0 && behindLive < m_options.bufferSecs)
      behindLive += available[--start].duration;
    // The oldest segment may be deleted before it can be downloaded
    if (start == 0 && available.size() > 3 && !playlist.ended)
      start = 1;
    m_nextSequence = available[start].sequence;
  }

  m_ended = playlist.ended;
  m_firstAvailable = available.front().sequence;

  if (m_firstAvailable > m_nextSequence)
  {
    m_log(LogLevel::WARNING, "Lost " + std::to_string(m_firstAvailable - m_nextSequence) +
                                 " segment(s) that expired before the playlist could be updated");
    m_stats.skipped += static_cast<unsigned int>(m_firstAvailable - m_nextSequence);
    m_nextSequence = m_firstAvailable;
  }

  bool added = false;
  for (const auto& info : available)
  {
    if (info.sequence >= m_nextSequence)
    {
      Segment segment;
      segment.info = info;
      m_segments.emplace_back(std::move(segment));
      m_nextSequence = info.sequence + 1;
      added = true;
    }
    else if (Segment* known = Find(info.sequence))
    {
      // Access tokens and servers can change between playlist updates
      if (known->state == State::PENDING)
        known->info.url = info.url;
    }
  }
  return added;
}

void HlsBuffer::PlaylistLoop()
{
  bool failing = false;
  auto delay = std::chrono::milliseconds(1000);

  while (true)
  {
    {
      std::unique_lock<std::mutex> lock(m_mutex);
      if (m_ended || m_workReady.wait_for(lock, delay, [this] { return m_abort; }))
        return;
      m_playlistTransfer = std::make_shared<Transfer>();
    }

    const Response response = m_fetch({m_url, 0, 0}, *m_playlistTransfer);
    if (m_playlistTransfer->abort)
      return;

    Playlist playlist;
    if (response.ok)
      playlist = ParsePlaylist(response.data,
                               response.effectiveUrl.empty() ? m_url : response.effectiveUrl);

    if (!playlist.supported)
    {
      if (!failing)
        m_log(LogLevel::WARNING, "Playlist update failed, retrying");
      delay = failing ? std::min(delay * 2, std::chrono::milliseconds(4000))
                      : std::chrono::milliseconds(500);
      failing = true;
      continue;
    }

    if (failing)
      m_log(LogLevel::INFO, "Playlist update succeeded again");
    failing = false;

    bool added;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      added = Merge(playlist);
      // As HLS requires: wait a segment length after a change, half of it otherwise
      const double secs = added ? playlist.segments.back().duration : m_targetDuration / 2;
      delay = std::chrono::milliseconds(static_cast<int>(std::clamp(secs, 1.0, 10.0) * 1000));
    }
    m_workReady.notify_all();
    m_dataReady.notify_all();
  }
}

void HlsBuffer::SplitIntoPieces(Segment& segment)
{
  if (segment.state != State::PENDING || segment.size > 0 || segment.pieces.empty())
    return;

  for (const auto& download : segment.pieces.front().downloads)
    segment.size = std::max(segment.size, download.transfer->fileSize.load());

  const size_t length = segment.pieces.front().length;
  for (size_t offset = length; length > 0 && offset < segment.size; offset += length)
  {
    Piece piece;
    piece.offset = offset;
    piece.length = std::min(length, segment.size - offset);
    segment.pieces.emplace_back(std::move(piece));
  }
}

HlsBuffer::Job HlsBuffer::NextDownload()
{
  const auto now = Clock::now();
  for (auto& segment : m_segments)
  {
    if (segment.state != State::PENDING)
      continue;
    // The segment the reader needs next must never wait for memory
    if (m_bufferedBytes >= m_options.maxBytes && &segment != &m_segments.front())
      return {};

    if (segment.pieces.empty())
    {
      Piece piece;
      piece.length = m_useRanges ? m_options.pieceBytes : 0;
      segment.pieces.emplace_back(std::move(piece));
    }
    SplitIntoPieces(segment);

    for (auto& piece : segment.pieces)
    {
      if (piece.state == State::PENDING && piece.retryAt <= now)
        return {&segment, &piece};
    }

    // While the viewer is waiting, the segment needed next gets all of the bandwidth
    if (m_requiredSecs > 0.0)
      return {};
  }
  return {};
}

HlsBuffer::Job HlsBuffer::NextRace()
{
  // Only the first piece that is still missing holds up everything behind it
  const auto segment = std::find_if(m_segments.begin(), m_segments.end(), [](const Segment& candidate) {
    return candidate.state == State::PENDING;
  });
  if (segment == m_segments.end())
    return {};
  const auto piece = std::find_if(segment->pieces.begin(), segment->pieces.end(), [](const Piece& candidate) {
    return candidate.state != State::READY;
  });
  if (piece == segment->pieces.end() || piece->state != State::ACTIVE ||
      piece->downloads.size() >= MAX_RACING_DOWNLOADS)
    return {};

  // A whole file may take as long as it plays, a piece of it has to be faster
  const auto now = Clock::now();
  const std::chrono::duration<double> tooLong(piece->length > 0 ? segment->info.duration / 2
                                                                : segment->info.duration);
  for (auto& download : piece->downloads)
  {
    const size_t received = download.transfer->received;
    if (received != download.progress)
    {
      download.progress = received;
      download.progressAt = now;
    }
    if (now - download.started < tooLong && now - download.progressAt < NO_PROGRESS_TIME)
      return {}; // this one is still doing fine
  }
  return {&*segment, &*piece};
}

HlsBuffer::Job HlsBuffer::FindJob(const std::shared_ptr<Transfer>& transfer)
{
  for (auto& segment : m_segments)
  {
    for (auto& piece : segment.pieces)
    {
      for (const auto& download : piece.downloads)
      {
        if (download.transfer == transfer)
          return {&segment, &piece};
      }
    }
  }
  return {};
}

void HlsBuffer::EndDownloads(Piece& piece)
{
  for (auto& download : piece.downloads)
    download.transfer->abort = true;
  piece.downloads.clear();
}

void HlsBuffer::Skip(Segment& segment)
{
  m_log(LogLevel::WARNING, "Skipping a segment that could not be downloaded");
  for (auto& piece : segment.pieces)
    EndDownloads(piece);
  segment.pieces.clear();
  segment.state = State::SKIPPED;
  ++m_stats.skipped;
}

void HlsBuffer::OnPieceFailed(Segment& segment, Piece& piece)
{
  ++piece.attempts;
  const bool expired = segment.info.sequence < m_firstAvailable;
  if (piece.attempts >= (expired ? MAX_ATTEMPTS_EXPIRED : MAX_ATTEMPTS))
  {
    Skip(segment);
    return;
  }
  ++m_stats.retries;
  piece.state = State::PENDING;
  piece.retryAt = Clock::now() + std::min<Clock::duration>(250ms * (1 << piece.attempts), 4s);
}

void HlsBuffer::OnPieceReady(Segment& segment)
{
  SplitIntoPieces(segment);
  if (std::any_of(segment.pieces.begin(), segment.pieces.end(),
                  [](const Piece& piece) { return piece.state != State::READY; }))
    return;

  std::string data = std::move(segment.pieces.front().data);
  data.reserve(segment.size);
  for (size_t i = 1; i < segment.pieces.size(); ++i)
    data += segment.pieces[i].data;

  const unsigned int attempts = segment.pieces.front().attempts;
  segment.pieces.clear();
  segment.size = 0;

  if (TrimToTransportStream(data))
  {
    segment.data = std::move(data);
    segment.state = State::READY;
    m_bufferedBytes += segment.data.size();
    return;
  }

  // Not a video, for example an error page. Start over with the whole segment.
  Piece piece;
  piece.length = m_useRanges ? m_options.pieceBytes : 0;
  piece.attempts = attempts;
  segment.pieces.emplace_back(std::move(piece));
  OnPieceFailed(segment, segment.pieces.front());
}

bool HlsBuffer::TrimToTransportStream(std::string& data)
{
  size_t start = 0;
  while (start < TS_PACKET_SIZE && start + TS_PACKET_SIZE < data.size() &&
         (data[start] != TS_SYNC_BYTE || data[start + TS_PACKET_SIZE] != TS_SYNC_BYTE))
    ++start;

  if (start == TS_PACKET_SIZE || start + TS_PACKET_SIZE >= data.size())
    return false;

  data.erase(0, start);
  data.resize(data.size() - data.size() % TS_PACKET_SIZE);
  return true;
}

void HlsBuffer::DownloadLoop(bool racesOnly)
{
  std::unique_lock<std::mutex> lock(m_mutex);
  while (!m_abort)
  {
    Job job = NextRace();
    if (job)
      ++m_stats.races;
    else if (!racesOnly)
      job = NextDownload();

    if (!job)
    {
      // Short, because the size of a segment becomes known during its first download
      m_workReady.wait_for(lock, 50ms);
      continue;
    }

    const Request request{job.segment->info.url, job.piece->offset, job.piece->length};
    const auto transfer = std::make_shared<Transfer>();
    const auto started = Clock::now();
    job.piece->state = State::ACTIVE;
    job.piece->downloads.push_back({transfer, started, started, 0});

    lock.unlock();
    Response response = m_fetch(request, *transfer);
    lock.lock();

    if (m_abort)
      return;

    // Gone if another download has completed this piece in the meantime
    job = FindJob(transfer);
    if (!job)
      continue;
    Segment& segment = *job.segment;
    Piece& piece = *job.piece;

    if (response.ok && request.length > 0 && !response.partial)
    {
      // The server ignored the range and has sent the whole file
      m_log(LogLevel::INFO, "The server does not support range requests");
      m_useRanges = false;
      for (auto& other : segment.pieces)
        EndDownloads(other);
      segment.pieces.resize(1);
      segment.pieces.front().state = State::READY;
      segment.pieces.front().length = 0;
      segment.pieces.front().data = std::move(response.data);
      OnPieceReady(segment);
    }
    else if (response.ok &&
             (request.length == 0 ||
              response.data.size() == std::min(request.length, transfer->fileSize - request.offset)))
    {
      SplitIntoPieces(segment); // may move the pieces
      job = FindJob(transfer);
      job.piece->data = std::move(response.data);
      job.piece->state = State::READY;
      EndDownloads(*job.piece);
      OnPieceReady(segment);
    }
    else
    {
      piece.downloads.erase(
          std::remove_if(piece.downloads.begin(), piece.downloads.end(),
                         [&transfer](const Download& download) { return download.transfer == transfer; }),
          piece.downloads.end());
      if (piece.downloads.empty()) // otherwise another connection is still trying
        OnPieceFailed(segment, piece);
    }

    m_dataReady.notify_all();
    m_workReady.notify_all();
  }
}

void HlsBuffer::DropSkipped()
{
  while (!m_segments.empty() && m_segments.front().state == State::SKIPPED)
    m_segments.pop_front();
}

double HlsBuffer::ReadySecs() const
{
  double secs = 0.0;
  for (const auto& segment : m_segments)
  {
    if (segment.state == State::READY)
      secs += segment.info.duration;
    else if (segment.state != State::SKIPPED)
      break;
  }
  return secs;
}

bool HlsBuffer::Playable() const
{
  if (m_segments.empty())
    return m_ended;
  if (m_segments.front().state != State::READY)
    return false;
  if (m_requiredSecs <= 0.0 || ReadySecs() + 0.5 >= m_requiredSecs ||
      m_bufferedBytes >= m_options.maxBytes)
    return true;
  // Nothing more to wait for if everything that is known has been downloaded already
  return std::all_of(m_segments.begin(), m_segments.end(), [](const Segment& segment) {
    return segment.state == State::READY || segment.state == State::SKIPPED;
  });
}

bool HlsBuffer::WaitUntilReady(std::chrono::milliseconds timeout)
{
  std::unique_lock<std::mutex> lock(m_mutex);
  m_dataReady.wait_for(lock, timeout, [this] {
    DropSkipped();
    return m_abort || Playable();
  });
  return !m_abort && !m_segments.empty() && Playable();
}

int HlsBuffer::Read(uint8_t* buffer, size_t size, std::chrono::milliseconds timeout)
{
  std::unique_lock<std::mutex> lock(m_mutex);
  DropSkipped();

  if (!m_abort && !Playable())
  {
    if (!m_starving)
    {
      m_starving = true;
      m_starvingSince = Clock::now();
    }

    m_dataReady.wait_for(lock, timeout, [this] {
      DropSkipped();
      return m_abort || Playable();
    });

    if (m_abort || !Playable())
    {
      if (m_requiredSecs <= 0.0 && Clock::now() - m_starvingSince > PLAYER_QUEUE_TIME)
      {
        ++m_stats.underruns;
        m_requiredSecs = REBUFFER_SECS;
        m_log(LogLevel::WARNING, "Buffer ran empty, the server delivers slower than real time");
      }
      return -1;
    }
  }

  if (m_abort)
    return -1;

  m_starving = false;
  if (m_requiredSecs > 0.0)
  {
    m_requiredSecs = 0.0;
    m_workReady.notify_all();
  }

  if (m_segments.empty())
    return 0;

  Segment& segment = m_segments.front();
  const size_t length = std::min(size, segment.data.size() - m_readOffset);
  std::memcpy(buffer, segment.data.data() + m_readOffset, length);
  m_readOffset += length;

  if (m_readOffset == segment.data.size())
  {
    m_bufferedBytes -= segment.data.size();
    m_readOffset = 0;
    m_segments.pop_front();
    ++m_stats.played;

    const double buffered = ReadySecs();
    // The first segments go straight into the player's own queue
    if (m_stats.played > 3 &&
        (m_stats.minBufferedSecs < 0.0 || buffered < m_stats.minBufferedSecs))
      m_stats.minBufferedSecs = buffered;
    m_workReady.notify_all();
  }
  return static_cast<int>(length);
}

double HlsBuffer::GetBufferedSecs() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return ReadySecs();
}

HlsBuffer::Stats HlsBuffer::GetStats() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_stats;
}
