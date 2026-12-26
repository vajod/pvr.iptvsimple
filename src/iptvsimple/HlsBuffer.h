/*
 *  Copyright (C) 2005-2026 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace iptvsimple
{
/*!
 * Read-ahead buffer for live HLS streams made of plain MPEG-TS segments.
 *
 * Kodi's player queue holds at most 8 seconds, which is less than one typical HLS
 * segment, so a single slow segment stalls playback. This class starts playback
 * further behind the live edge and downloads the segments up to the live edge in the
 * background, retrying failures. Only complete segments are handed to the reader.
 *
 * Many servers limit the speed of a connection to less than the bitrate of the video.
 * Segments are therefore split into pieces that are downloaded over several connections,
 * provided the server supports range requests.
 *
 * It has no dependency on Kodi: all network access goes through the Fetch callback.
 */
class HlsBuffer
{
public:
  struct Options
  {
    int bufferSecs = 60; // how far behind the live edge to start
    int startSecs = 10; // data required before playback starts
    int connections = 4; // parallel downloads
    size_t pieceBytes = 1536 * 1024;
    // Less on 32-bit devices such as TVs, where memory is scarce
    size_t maxBytes = (sizeof(void*) < 8 ? 64 : 192) * 1024 * 1024;
  };

  struct Request
  {
    std::string url;
    size_t offset = 0;
    size_t length = 0; // 0 requests the whole file
  };

  struct Response
  {
    bool ok = false;
    bool partial = false; // the server honoured the requested range
    std::string data;
    std::string effectiveUrl; // after redirects, may be empty
  };

  enum class LogLevel
  {
    DEBUG,
    INFO,
    WARNING
  };

  // Shared between a running download and whoever supervises it
  struct Transfer
  {
    std::atomic<bool> abort{false};
    std::atomic<size_t> received{0};
    std::atomic<size_t> fileSize{0}; // set as soon as a partial response reveals it
  };

  // Called from several threads. Must keep transfer up to date and return
  // as soon as possible once transfer.abort becomes true.
  using Fetch = std::function<Response(const Request& request, Transfer& transfer)>;
  using Log = std::function<void(LogLevel level, const std::string& message)>;

  struct PlaylistSegment
  {
    int64_t sequence = 0;
    double duration = 0.0;
    std::string url;
  };

  struct Playlist
  {
    bool supported = false; // a media playlist with unencrypted, whole-file TS segments
    bool ended = false;
    double targetDuration = 10.0;
    std::vector<PlaylistSegment> segments;
  };

  struct Stats
  {
    unsigned int played = 0;
    unsigned int skipped = 0;
    unsigned int retries = 0;
    unsigned int races = 0; // slow downloads that were given a second connection
    unsigned int underruns = 0;
    double minBufferedSecs = -1.0;
  };

  static Playlist ParsePlaylist(const std::string& text, const std::string& baseUrl);
  static std::string ResolveUrl(const std::string& baseUrl, const std::string& reference);

  HlsBuffer(const std::string& url,
            const Playlist& initialPlaylist,
            const Options& options,
            Fetch fetch,
            Log log);
  ~HlsBuffer();

  HlsBuffer(const HlsBuffer&) = delete;
  HlsBuffer& operator=(const HlsBuffer&) = delete;

  // Blocks until enough data for playback is available.
  bool WaitUntilReady(std::chrono::milliseconds timeout);

  // Returns the number of bytes read, 0 at the end of the stream, -1 if no data arrived in time.
  int Read(uint8_t* buffer, size_t size, std::chrono::milliseconds timeout);

  // Signals all threads to finish without waiting for them. The destructor waits.
  void Stop();

  double GetBufferedSecs() const;
  Stats GetStats() const;

private:
  using Clock = std::chrono::steady_clock;

  enum class State
  {
    PENDING,
    ACTIVE,
    READY,
    SKIPPED
  };

  struct Download
  {
    std::shared_ptr<Transfer> transfer;
    Clock::time_point started;
    Clock::time_point progressAt;
    size_t progress = 0;
  };

  struct Piece
  {
    size_t offset = 0;
    size_t length = 0; // 0 for the whole file
    State state = State::PENDING;
    unsigned int attempts = 0;
    Clock::time_point retryAt{};
    std::vector<Download> downloads; // more than one while racing
    std::string data;
  };

  struct Segment
  {
    PlaylistSegment info;
    State state = State::PENDING; // PENDING until complete, never ACTIVE
    std::vector<Piece> pieces; // just the first one until the size is known
    size_t size = 0;
    std::string data;
  };

  struct Job
  {
    Segment* segment = nullptr;
    Piece* piece = nullptr;
    explicit operator bool() const { return piece != nullptr; }
  };

  void PlaylistLoop();
  void DownloadLoop(bool racesOnly);

  // The functions below require m_mutex to be held
  bool Merge(const Playlist& playlist);
  Segment* Find(int64_t sequence);
  Job NextDownload();
  Job NextRace();
  Job FindJob(const std::shared_ptr<Transfer>& transfer);
  void SplitIntoPieces(Segment& segment);
  void OnPieceFailed(Segment& segment, Piece& piece);
  void OnPieceReady(Segment& segment);
  void Skip(Segment& segment);
  static void EndDownloads(Piece& piece);
  void DropSkipped();
  double ReadySecs() const;
  bool Playable() const;

  static bool TrimToTransportStream(std::string& data);

  const std::string m_url;
  const Options m_options;
  const Fetch m_fetch;
  const Log m_log;

  mutable std::mutex m_mutex;
  std::condition_variable m_dataReady;
  std::condition_variable m_workReady;
  bool m_abort = false;
  std::shared_ptr<Transfer> m_playlistTransfer;

  std::deque<Segment> m_segments;
  size_t m_readOffset = 0; // within the first segment
  size_t m_bufferedBytes = 0;
  int64_t m_nextSequence = -1;
  int64_t m_firstAvailable = 0; // oldest sequence still in the playlist
  double m_targetDuration = 10.0;
  double m_requiredSecs = 0.0; // data to collect before delivering, 0 when streaming normally
  bool m_ended = false;
  bool m_useRanges = true;
  bool m_starving = false;
  Clock::time_point m_starvingSince{};
  Stats m_stats;

  std::vector<std::thread> m_threads;
};
} // namespace iptvsimple
