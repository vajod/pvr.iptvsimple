/*
 *  Copyright (C) 2005-2026 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

// Standalone test, needs no Kodi:
//   g++ -std=c++17 -pthread -Isrc/iptvsimple tests/HlsBufferTest.cpp src/iptvsimple/HlsBuffer.cpp -o hlstest && ./hlstest

#include "HlsBuffer.h"

#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>

using namespace iptvsimple;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

#define CHECK(condition) \
  do \
  { \
    if (!(condition)) \
    { \
      std::printf("FAILED line %d: %s\n", __LINE__, #condition); \
      std::exit(1); \
    } \
  } while (false)

namespace
{
// Live server with one second segments. Every segment holds its number in each packet.
struct Server
{
  std::mutex mutex;
  Clock::time_point start = Clock::now();
  int window = 10;
  int64_t base = 100;
  std::map<int64_t, int> failures; // how often a segment fails
  std::map<int64_t, std::chrono::milliseconds> delays;
  std::set<int64_t> stuckOnce; // the first download of these hangs
  int playlistFailures = 0;
  bool ranges = true;
  int requests = 0;

  std::string Playlist()
  {
    const int64_t first = base + std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - start).count();
    std::string text = "#EXTM3U\r\n#EXT-X-VERSION:3\r\n#EXT-X-TARGETDURATION:1\r\n#EXT-X-MEDIA-SEQUENCE:" + std::to_string(first) + "\r\n";
    for (int64_t i = first; i < first + window; ++i)
      text += "#EXTINF:1.000,\r\n" + std::to_string(i) + ".ts?md5=x\r\n";
    return text;
  }

  HlsBuffer::Response Fetch(const HlsBuffer::Request& request, HlsBuffer::Transfer& transfer)
  {
    const std::string& url = request.url;
    HlsBuffer::Response response;
    if (url.find(".m3u8") != std::string::npos)
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (playlistFailures > 0)
      {
        --playlistFailures;
        return response;
      }
      response.data = Playlist();
      response.ok = true;
      return response;
    }

    const int64_t number = std::atoll(url.c_str() + url.rfind('/') + 1);
    std::chrono::milliseconds delay{50};
    bool fail = false;
    {
      std::lock_guard<std::mutex> lock(mutex);
      ++requests;
      if (delays.count(number))
      {
        delay = delays[number];
        if (delay < 10s) // a slow start, not a hanging server
          delays.erase(number);
      }
      if (stuckOnce.erase(number))
        delay = 60s;
      if (failures.count(number) && failures[number] > 0)
      {
        --failures[number];
        fail = true;
      }
    }
    if (ranges && request.length > 0)
      transfer.fileSize = 50 * 188;
    for (auto end = Clock::now() + delay; Clock::now() < end && !transfer.abort;)
      std::this_thread::sleep_for(5ms);
    if (fail || transfer.abort)
      return response;
    std::string packet(188, static_cast<char>(number));
    packet[0] = 0x47;
    for (int i = 0; i < 50; ++i)
      response.data += packet;
    if (ranges && request.length > 0)
    {
      response.partial = true;
      response.data = response.data.substr(request.offset, request.length);
    }
    response.ok = true;
    return response;
  }
};

std::unique_ptr<HlsBuffer> Open(Server& server, HlsBuffer::Options options)
{
  const std::string url = "http://host/dir/index.m3u8";
  return std::make_unique<HlsBuffer>(
      url, HlsBuffer::ParsePlaylist(server.Playlist(), url), options,
      [&server](const HlsBuffer::Request& r, HlsBuffer::Transfer& transfer) { return server.Fetch(r, transfer); },
      [](HlsBuffer::LogLevel, const std::string&) {});
}

// Reads at up to full speed for the given time, returns the segment numbers in order
std::vector<int> Drain(HlsBuffer& buffer, std::chrono::milliseconds time)
{
  std::vector<int> numbers;
  std::vector<uint8_t> data;
  uint8_t chunk[1000];
  for (auto end = Clock::now() + time; Clock::now() < end || data.size() % 188 != 0;)
  {
    const int length = buffer.Read(chunk, sizeof(chunk), 100ms);
    if (length > 0)
      data.insert(data.end(), chunk, chunk + length);
  }
  CHECK(data.size() % 188 == 0);
  for (size_t i = 0; i < data.size(); i += 188)
  {
    CHECK(data[i] == 0x47);
    if (numbers.empty() || numbers.back() != data[i + 1])
      numbers.push_back(data[i + 1]);
  }
  return numbers;
}

bool Consecutive(const std::vector<int>& numbers)
{
  for (size_t i = 1; i < numbers.size(); ++i)
    if (numbers[i] != numbers[i - 1] + 1)
      return false;
  return numbers.size() > 1;
}

void TestParser()
{
  CHECK(HlsBuffer::ResolveUrl("http://h:80/a/b.m3u8?x=/y", "c.ts?q") == "http://h:80/a/c.ts?q");
  CHECK(HlsBuffer::ResolveUrl("http://h/a/b.m3u8", "/c.ts") == "http://h/c.ts");
  CHECK(HlsBuffer::ResolveUrl("http://h", "c.ts") == "http://h/c.ts");
  CHECK(HlsBuffer::ResolveUrl("https://h/a", "//k/c.ts") == "https://k/c.ts");
  CHECK(HlsBuffer::ResolveUrl("http://h/a", "http://k/c.ts") == "http://k/c.ts");
  CHECK(HlsBuffer::ResolveUrl("http://h/a/b", "c.ts?u=http://z/") == "http://h/a/c.ts?u=http://z/");

  const auto parse = [](const std::string& text) { return HlsBuffer::ParsePlaylist(text, "http://h/i.m3u8"); };
  const auto list = parse("#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-MEDIA-SEQUENCE:664311\n#EXT-X-TARGETDURATION:11\n"
                          "#EXTINF:10.000000,\nhttp://1.2.3.4:80/x/a.ts?md5=Q\n#EXTINF:9.5,\nhttp://1.2.3.4:80/x/b.ts?md5=R\n");
  CHECK(list.supported && !list.ended && list.segments.size() == 2);
  CHECK(list.segments[1].sequence == 664312 && list.segments[1].duration == 9.5);
  CHECK(!parse("#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=1\nlow.m3u8\n").supported);
  CHECK(!parse("#EXTM3U\n#EXT-X-KEY:METHOD=AES-128,URI=\"k\"\n#EXTINF:1,\na.ts\n").supported);
  CHECK(parse("#EXTM3U\n#EXT-X-KEY:METHOD=NONE\n#EXTINF:1,\na.ts\n").supported);
  CHECK(!parse("#EXTM3U\n#EXT-X-MAP:URI=\"i.mp4\"\n#EXTINF:1,\na.m4s\n").supported);
  CHECK(!parse("<html>error</html>").supported);
  CHECK(!parse("").supported);
}

void TestPlayback(size_t pieceBytes, bool ranges)
{
  HlsBuffer::Options options;
  options.connections = 2;
  options.pieceBytes = pieceBytes;
  options.bufferSecs = 6;
  options.startSecs = 3;

  { // Starts at the requested distance, in order, across failures and slow segments
    Server server;
    server.ranges = ranges;
    server.failures = {{105, 2}, {112, 3}};
    server.delays = {{107, 1500ms}};
    server.playlistFailures = 2;
    auto buffer = Open(server, options);
    CHECK(buffer->WaitUntilReady(3s));
    CHECK(buffer->GetBufferedSecs() >= 2.5);
    const auto numbers = Drain(*buffer, 9s);
    CHECK(numbers.front() == 104);
    CHECK(Consecutive(numbers));
    CHECK(numbers.back() >= 115);
    CHECK(buffer->GetStats().retries >= 5 && buffer->GetStats().skipped == 0);
  }
  { // Stuck connections are overtaken by a second one, even if all of them are stuck
    Server server;
    server.ranges = ranges;
    server.stuckOnce = {108, 109, 110, 111};
    auto buffer = Open(server, options);
    const auto numbers = Drain(*buffer, 14s);
    CHECK(numbers.front() == 104);
    CHECK(Consecutive(numbers));
    CHECK(numbers.back() >= 120);
    CHECK(buffer->GetStats().races >= 4 && buffer->GetStats().skipped == 0);
  }
  { // A segment that never arrives is skipped and playback goes on
    Server server;
    server.ranges = ranges;
    server.failures = {{106, 1000}};
    auto buffer = Open(server, options);
    const auto numbers = Drain(*buffer, 13s);
    CHECK(buffer->GetStats().skipped == 1);
    CHECK(numbers[0] == 104 && numbers[1] == 105 && numbers[2] == 107 && numbers.back() >= 112);
  }
  { // The server restarts its numbering
    Server server;
    server.ranges = ranges;
    server.base = 100;
    auto buffer = Open(server, options);
    Drain(*buffer, 2s);
    {
      std::lock_guard<std::mutex> lock(server.mutex);
      server.base = 10;
      server.start = Clock::now();
    }
    const auto numbers = Drain(*buffer, 6s);
    CHECK(numbers.back() >= 20 && numbers.back() < 100);
  }
  { // Memory is limited, and reading releases it
    Server server;
    server.ranges = ranges;
    options.maxBytes = 2 * 188 * 50;
    auto buffer = Open(server, options);
    std::this_thread::sleep_for(1s);
    CHECK(buffer->GetBufferedSecs() <= 4.0); // limit plus downloads that were in progress
    CHECK(Consecutive(Drain(*buffer, 3s)));
    options.maxBytes = 1 << 28;
  }
  { // Stopping is prompt while a download hangs, and unblocks the reader
    Server server;
    server.ranges = ranges;
    for (int i = 100; i < 120; ++i)
      server.delays[i] = 60s;
    auto buffer = Open(server, options);
    CHECK(!buffer->WaitUntilReady(200ms));
    std::thread stopper([&] { std::this_thread::sleep_for(200ms); buffer->Stop(); });
    const auto started = Clock::now();
    uint8_t byte;
    CHECK(buffer->Read(&byte, 1, 10s) == -1);
    stopper.join();
    buffer.reset();
    CHECK(Clock::now() - started < 1s);
  }
}
} // unnamed namespace

int main()
{
  TestParser();
  TestPlayback(1 << 20, true); // segments fit into one piece
  TestPlayback(1000, true); // ten pieces, not aligned to packets
  TestPlayback(1000, false); // server without range support
  std::printf("All tests passed\n");
}
