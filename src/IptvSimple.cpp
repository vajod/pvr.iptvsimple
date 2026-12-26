/*
 *  Copyright (C) 2005-2021 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#include "IptvSimple.h"

#include "iptvsimple/InstanceSettings.h"
#include "iptvsimple/XtreamCodes.h"
#include "iptvsimple/utilities/Logger.h"
#include "iptvsimple/utilities/StreamUtils.h"
#include "iptvsimple/utilities/TimeUtils.h"
#include "iptvsimple/utilities/WebUtils.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ctime>

#include <kodi/Filesystem.h>
#include <kodi/tools/StringUtils.h>

using namespace iptvsimple;
using namespace iptvsimple::data;
using namespace iptvsimple::utilities;
using namespace kodi::tools;

namespace
{
constexpr int HLS_CONNECTION_TIMEOUT_SECS = 5;
constexpr auto HLS_OPEN_TIMEOUT = std::chrono::seconds(45);
// Keep reads short so that stopping stays responsive and Kodi can show it is buffering. Allow
// longer while Kodi is still detecting the streams, as it treats a failed read as an error then.
constexpr auto HLS_READ_TIMEOUT = std::chrono::milliseconds(1000);
constexpr auto HLS_PROBE_READ_TIMEOUT = std::chrono::milliseconds(10000);
constexpr uint64_t HLS_PROBE_BYTES = 5 * 1024 * 1024;

HlsBuffer::Response FetchUrl(const HlsBuffer::Request& request, HlsBuffer::Transfer& transfer)
{
  HlsBuffer::Response response;
  kodi::vfs::CFile file;
  if (transfer.abort || !file.CURLCreate(request.url))
    return response;

  file.CURLAddOption(ADDON_CURL_OPTION_PROTOCOL, "connection-timeout",
                     std::to_string(HLS_CONNECTION_TIMEOUT_SECS));
  file.CURLAddOption(ADDON_CURL_OPTION_PROTOCOL, "seekable", "0");
  if (request.length > 0)
    file.CURLAddOption(ADDON_CURL_OPTION_HEADER, "Range",
                       "bytes=" + std::to_string(request.offset) + "-" + std::to_string(request.offset + request.length - 1));
  if (!file.CURLOpen(ADDON_READ_NO_CACHE))
    return response;

  if (request.length > 0)
  {
    // "bytes 0-1023/9437184"
    const std::string range = file.GetPropertyValue(ADDON_FILE_PROPERTY_RESPONSE_HEADER, "Content-Range");
    const size_t slash = range.find('/');
    if (slash != std::string::npos)
      transfer.fileSize = static_cast<size_t>(std::strtoull(range.c_str() + slash + 1, nullptr, 10));
    response.partial = transfer.fileSize > 0;
  }

  response.effectiveUrl = file.GetPropertyValue(ADDON_FILE_PROPERTY_EFFECTIVE_URL, "");

  const int64_t expected = file.GetLength();
  if (expected > 0)
    response.data.reserve(static_cast<size_t>(expected));

  std::vector<char> buffer(64 * 1024);
  ssize_t length = -1;
  while (!transfer.abort && (length = file.Read(buffer.data(), buffer.size())) > 0)
  {
    response.data.append(buffer.data(), static_cast<size_t>(length));
    transfer.received = response.data.size();
  }

  // A dropped connection must not pass for a complete file
  response.ok = !transfer.abort && length == 0 && !response.data.empty() &&
                (expected <= 0 || static_cast<int64_t>(response.data.size()) == expected);
  return response;
}

void LogHls(HlsBuffer::LogLevel level, const std::string& message)
{
  const LogLevel addonLevel = level == HlsBuffer::LogLevel::WARNING ? LEVEL_WARNING
                              : level == HlsBuffer::LogLevel::INFO  ? LEVEL_INFO
                                                                    : LEVEL_DEBUG;
  Logger::Log(addonLevel, "HlsBuffer - %s", message.c_str());
}
} // unnamed namespace

IptvSimple::IptvSimple(const kodi::addon::IInstanceInfo& instance) : iptvsimple::IConnectionListener(instance), m_settings(new InstanceSettings(*this, instance))
{
  m_channels.Clear();
  m_channelGroups.Clear();
  m_providers.Clear();
  m_epg.Clear();
  m_media.Clear();
  connectionManager = new ConnectionManager(*this, m_settings);
}

IptvSimple::~IptvSimple()
{
  CloseLiveStream();
  m_closingHlsBuffers.clear(); // waits for them

  Logger::Log(LEVEL_DEBUG, "%s Stopping update thread...", __FUNCTION__);
  m_running = false;
  if (m_thread.joinable())
    m_thread.join();

  std::lock_guard<std::mutex> lock(m_mutex);
  m_channels.Clear();
  m_channelGroups.Clear();
  m_providers.Clear();
  m_epg.Clear();

  if (connectionManager)
    connectionManager->Stop();
  delete connectionManager;
}

/* **************************************************************************
 * Connection
 * *************************************************************************/

void IptvSimple::ConnectionLost()
{
  Logger::Log(LEVEL_INFO, "%s Could not validiate M3U after startup, but ignoring as startup is all we care about.", __func__);
}

void IptvSimple::ConnectionEstablished()
{
  m_channels.Init();
  m_channelGroups.Init();
  m_providers.Init();
  m_playlistLoader.Init();
  // Taken before loading, so a change made while loading is still picked up
  ResetWatchedFiles();
  if (!m_playlistLoader.LoadPlayList())
  {
    m_channels.ChannelsLoadFailed();
    m_channelGroups.ChannelGroupsLoadFailed();
  }
  m_epg.Init(EpgMaxPastDays(), EpgMaxFutureDays());

  kodi::Log(ADDON_LOG_INFO, "%s Starting separate client update thread...", __FUNCTION__);

  m_running = true;
  m_thread = std::thread([&] { Process(); });
}

bool IptvSimple::Initialise()
{
  std::lock_guard<std::mutex> lock(m_mutex);

  connectionManager->Start();

  return true;
}

PVR_ERROR IptvSimple::OnSystemSleep()
{
  connectionManager->OnSleep();
  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR IptvSimple::OnSystemWake()
{
  connectionManager->OnWake();
  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR IptvSimple::GetCapabilities(kodi::addon::PVRCapabilities& capabilities)
{
  capabilities.SetSupportsEPG(true);
  capabilities.SetSupportsTV(true);
  capabilities.SetSupportsRadio(true);
  capabilities.SetSupportsChannelGroups(true);
  capabilities.SetSupportsProviders(true);
  capabilities.SetSupportsRecordingsRename(false);
  capabilities.SetSupportsRecordingsLifetimeChange(false);
  capabilities.SetSupportsDescrambleInfo(false);
  capabilities.SetSupportsRecordings(true);
  capabilities.SetSupportsRecordingsDelete(false);
  capabilities.SetHandlesInputStream(true);

  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR IptvSimple::GetBackendName(std::string& name)
{
  name = "IPTV Simple";
  return PVR_ERROR_NO_ERROR;
}
PVR_ERROR IptvSimple::GetBackendVersion(std::string& version)
{
  // Some linux platform require the full string initialisation here to compile. No idea why.
  version = std::string(STR(IPTV_VERSION));
  return PVR_ERROR_NO_ERROR;
}
PVR_ERROR IptvSimple::GetConnectionString(std::string& connection)
{
  connection = "connected";
  return PVR_ERROR_NO_ERROR;
}

void IptvSimple::Process()
{
  unsigned int refreshTimer = 0;
  time_t lastRefreshTimeSeconds = std::time(nullptr);
  int lastRefreshHour = m_settings->GetM3URefreshHour(); //ignore if we start during same hour

  while (m_running)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(PROCESS_LOOP_WAIT_SECS * 1000));

    time_t currentRefreshTimeSeconds = std::time(nullptr);
    std::tm timeInfo = SafeLocaltime(currentRefreshTimeSeconds);
    refreshTimer += static_cast<unsigned int>(currentRefreshTimeSeconds - lastRefreshTimeSeconds);
    lastRefreshTimeSeconds = currentRefreshTimeSeconds;

    if (m_settings->GetM3URefreshMode() == RefreshMode::REPEATED_REFRESH &&
        refreshTimer >= static_cast<unsigned int>(m_settings->GetM3URefreshIntervalMins() * 60))
      m_reloadChannelsGroupsAndEPG = true;

    if (m_settings->GetM3URefreshMode() == RefreshMode::ONCE_PER_DAY &&
        lastRefreshHour != timeInfo.tm_hour && timeInfo.tm_hour == m_settings->GetM3URefreshHour())
      m_reloadChannelsGroupsAndEPG = true;

    if (m_settings->ReloadOnLocalFileChange() && LocalFilesChanged())
    {
      Logger::Log(LEVEL_INFO, "%s - Local M3U/XMLTV file changed, reloading", __FUNCTION__);
      m_reloadChannelsGroupsAndEPG = true;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_running && m_reloadChannelsGroupsAndEPG)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(1000));

      m_settings->ReloadAddonInstanceSettings();
      // Taken before loading, so a change made while loading is still picked up
      ResetWatchedFiles();
      m_playlistLoader.ReloadPlayList();
      m_epg.ReloadEPG(); // Reloading EPG also updates media

      m_reloadChannelsGroupsAndEPG = false;
      refreshTimer = 0;
    }
    lastRefreshHour = timeInfo.tm_hour;
  }
}

/***************************************************************************
 * Local file change detection
 **************************************************************************/

IptvSimple::LocalFileState IptvSimple::GetLocalFileState(const std::string& path)
{
  LocalFileState state;
  kodi::vfs::FileStatus status;
  if (!path.empty() && kodi::vfs::StatFile(path, status))
  {
    state.modified = status.GetModificationTime();
    state.size = static_cast<int64_t>(status.GetSize());
  }
  return state;
}

void IptvSimple::ResetWatchedFiles()
{
  // Only local files are watched. An empty EPG path falls back to the url in the
  // M3U header, which is remote, so it is not watched either.
  m_watchedM3U.path = m_settings->GetM3UPathType() == PathType::LOCAL_PATH ? m_settings->GetM3UPath() : "";
  m_watchedEpg.path = m_settings->GetEpgPathType() == PathType::LOCAL_PATH ? m_settings->GetEpgPath() : "";

  for (WatchedFile* file : {&m_watchedM3U, &m_watchedEpg})
  {
    file->loaded = GetLocalFileState(file->path);
    file->seen = file->loaded;
  }
}

bool IptvSimple::WatchedFileChanged(WatchedFile& file)
{
  if (file.path.empty())
    return false;

  const LocalFileState current = GetLocalFileState(file.path);
  // A changed file is only reported once it was unchanged for a whole check
  // interval, so a file that is still being written is not loaded half done.
  // A missing file is not reported: reloading would only clear the channels.
  const bool exists = current.size >= 0;
  const bool changed = exists && current != file.loaded && current == file.seen;
  file.seen = current;
  return changed;
}

bool IptvSimple::LocalFilesChanged()
{
  // Both files are checked every time so each keeps an up to date 'seen' state
  const bool m3uChanged = WatchedFileChanged(m_watchedM3U);
  const bool epgChanged = WatchedFileChanged(m_watchedEpg);
  return m3uChanged || epgChanged;
}

/***************************************************************************
 * Providers
 **************************************************************************/

PVR_ERROR IptvSimple::GetProvidersAmount(int& amount)
{
  amount = m_providers.GetNumProviders();

  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR IptvSimple::GetProviders(kodi::addon::PVRProvidersResultSet& results)
{
  std::vector<kodi::addon::PVRProvider> providers;
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_providers.GetProviders(providers);
  }

  Logger::Log(LEVEL_DEBUG, "%s - providers available '%d'", __func__, providers.size());

  for (const auto& provider : providers)
    results.Add(provider);

  return PVR_ERROR_NO_ERROR;
}

/***************************************************************************
 * Channels
 **************************************************************************/

PVR_ERROR IptvSimple::GetChannelsAmount(int& amount)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  amount = m_channels.GetChannelsAmount();
  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR IptvSimple::GetChannels(bool radio, kodi::addon::PVRChannelsResultSet& results)
{
  std::lock_guard<std::mutex> lock(m_mutex);

  return m_channels.GetChannels(results, radio);
}

PVR_ERROR IptvSimple::GetChannelStreamProperties(const kodi::addon::PVRChannel& channel, PVR_SOURCE source, std::vector<kodi::addon::PVRStreamProperty>& properties)
{
  if (GetChannel(channel, m_currentChannel))
  {
    if (m_settings->GetM3UPathType() == PathType::XTREAM_CODES)
      XtreamCodes::WaitForFreeConnection(m_settings);

    std::string streamURL = m_currentChannel.GetStreamURL();

    // This reset will have no effect if we tried to play an epg tag as live
    // i.e GetEPGTagStreamProperties will have been called prior to GetChannelStreamProperties
    // So the state will not be reset as we need to carry the EPG entry details over to the timehifted live stream.
    m_catchupController.ResetCatchupState(); // TODO: we need this currently until we have a way to know the stream stops.

    // We always call the catchup controller regardless so it can cleanup state
    // whether or not it supports catchup in case there is any houskeeping to do
    // This also allows us to check if this is a catchup stream or not when we try to get the URL.
    std::map<std::string, std::string> catchupProperties;
    m_catchupController.ProcessChannelForPlayback(m_currentChannel, catchupProperties);

    const std::string catchupUrl = m_catchupController.GetCatchupUrl(m_currentChannel);
    if (!catchupUrl.empty())
      streamURL = catchupUrl;
    else
      streamURL = m_catchupController.ProcessStreamUrl(m_currentChannel);

    streamURL = StreamUtils::WebStreamExtractor(streamURL, m_currentChannel);

    // Without a stream URL property Kodi reads the stream from us, see OpenLiveStream
    if (catchupUrl.empty() && catchupProperties.empty() && PrepareHlsBuffer(channel, streamURL))
      properties.emplace_back(PVR_STREAM_PROPERTY_MIMETYPE, StreamUtils::GetMimeType(StreamType::TS));
    else
      StreamUtils::SetAllStreamProperties(properties, m_currentChannel, streamURL, catchupUrl.empty(), catchupProperties, m_settings, m_catchupController.GetKnownStreamType(streamURL)); // the catchup controller already looked up the type

    Logger::Log(LogLevel::LEVEL_INFO, "%s - Live %s URL: %s", __FUNCTION__, catchupUrl.empty() ? "Stream" : "Catchup", WebUtils::RedactUrl(streamURL).c_str());

    return PVR_ERROR_NO_ERROR;
  }

  return PVR_ERROR_SERVER_ERROR;
}

bool IptvSimple::PrepareHlsBuffer(const kodi::addon::PVRChannel& channel, const std::string& streamURL)
{
  // Anything that was explicitly configured to be played differently is left alone
  if (!m_settings->IsHlsBufferEnabled() || m_settings->UseInputstreamAdaptiveforHls() ||
      m_currentChannel.IsRadio() || !m_currentChannel.GetInputStreamName().empty() ||
      m_currentChannel.SupportsLiveStreamTimeshifting() ||
      (m_currentChannel.IsCatchupSupported() && m_currentChannel.CatchupSupportsTimeshifting()) ||
      !WebUtils::IsHttpUrl(streamURL) ||
      StreamUtils::GetStreamType(streamURL, m_currentChannel.GetProperty(PVR_STREAM_PROPERTY_MIMETYPE), false) != StreamType::HLS)
    return false;

  // The part after '|' holds HTTP headers for Kodi, which apply to the segments too
  const size_t optionsStart = streamURL.find('|');
  const std::string url = streamURL.substr(0, optionsStart);

  // One failed request must not cost the whole session its buffer
  HlsBuffer::Transfer transfer;
  HlsBuffer::Response response = FetchUrl({streamURL, 0, 0}, transfer);
  if (!response.ok)
    response = FetchUrl({streamURL, 0, 0}, transfer);
  HlsBuffer::Playlist playlist;
  if (response.ok)
    playlist = HlsBuffer::ParsePlaylist(response.data, response.effectiveUrl.empty() ? url : response.effectiveUrl);

  if (!playlist.supported || playlist.ended)
  {
    Logger::Log(LEVEL_INFO, "%s - Not a live playlist of plain MPEG-TS segments, playing without the read-ahead buffer", __FUNCTION__);
    return false;
  }

  std::lock_guard<std::mutex> lock(m_hlsMutex);
  m_preparedHlsStream = {channel.GetUniqueId(), streamURL, std::move(playlist)};
  return true;
}

std::shared_ptr<HlsBuffer> IptvSimple::GetHlsBuffer()
{
  std::lock_guard<std::mutex> lock(m_hlsMutex);
  return m_hlsBuffer;
}

bool IptvSimple::OpenLiveStream(const kodi::addon::PVRChannel& channel)
{
  CloseLiveStream();

  std::shared_ptr<HlsBuffer> buffer;
  {
    std::lock_guard<std::mutex> lock(m_hlsMutex);
    if (m_preparedHlsStream.url.empty() || m_preparedHlsStream.channelUid != channel.GetUniqueId())
      return false;

    HlsBuffer::Options options;
    options.bufferSecs = m_settings->GetHlsBufferSecs();
    options.startSecs = std::min(m_settings->GetHlsBufferStartSecs(), options.bufferSecs);
    options.connections = m_settings->GetHlsBufferConnections();

    const std::string& fullUrl = m_preparedHlsStream.url;
    const size_t optionsStart = fullUrl.find('|');
    const std::string httpOptions = optionsStart == std::string::npos ? "" : fullUrl.substr(optionsStart);

    buffer = std::make_shared<HlsBuffer>(
        fullUrl.substr(0, optionsStart), m_preparedHlsStream.playlist, options,
        [httpOptions](const HlsBuffer::Request& request, HlsBuffer::Transfer& transfer) { return FetchUrl({request.url + httpOptions, request.offset, request.length}, transfer); },
        LogHls);
    m_hlsBuffer = buffer;
    m_hlsBytesRead = 0;
    m_preparedHlsStream = {};
  }

  const auto started = std::chrono::steady_clock::now();
  if (!buffer->WaitUntilReady(HLS_OPEN_TIMEOUT))
  {
    Logger::Log(LEVEL_ERROR, "%s - No video received from the server", __FUNCTION__);
    CloseLiveStream();
    return false;
  }

  Logger::Log(LEVEL_INFO, "%s - Read-ahead buffer ready after %.1f s with %.0f s of video", __FUNCTION__,
              std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count(), buffer->GetBufferedSecs());
  return true;
}

void IptvSimple::CloseLiveStream()
{
  std::lock_guard<std::mutex> lock(m_hlsMutex);
  if (!m_hlsBuffer)
    return;

  const HlsBuffer::Stats stats = m_hlsBuffer->GetStats();
  Logger::Log(LEVEL_INFO, "%s - Read-ahead buffer: %u segments played, %u retries, %u second connections, %u skipped, ran empty %u times, lowest level %.0f s",
              __FUNCTION__, stats.played, stats.retries, stats.races, stats.skipped, stats.underruns, std::max(0.0, stats.minBufferedSecs));

  // A download that is stuck can take a while to give up, do not make the user wait for it
  m_hlsBuffer->Stop();
  m_closingHlsBuffers.erase(
      std::remove_if(m_closingHlsBuffers.begin(), m_closingHlsBuffers.end(),
                     [](const std::future<void>& closing) { return closing.wait_for(std::chrono::seconds(0)) == std::future_status::ready; }),
      m_closingHlsBuffers.end());
  m_closingHlsBuffers.emplace_back(std::async(std::launch::async, [buffer = std::move(m_hlsBuffer)]() mutable { buffer.reset(); }));
  m_hlsBuffer.reset();
}

int IptvSimple::ReadLiveStream(unsigned char* buffer, unsigned int size)
{
  const std::shared_ptr<HlsBuffer> hlsBuffer = GetHlsBuffer();
  if (!hlsBuffer)
    return -1;

  const int length = hlsBuffer->Read(buffer, size, m_hlsBytesRead < HLS_PROBE_BYTES ? HLS_PROBE_READ_TIMEOUT : HLS_READ_TIMEOUT);
  if (length > 0)
    m_hlsBytesRead += static_cast<uint64_t>(length);
  return length;
}

bool IptvSimple::CanPauseStream()
{
  return GetHlsBuffer() != nullptr;
}

bool IptvSimple::GetChannel(const kodi::addon::PVRChannel& channel, Channel& myChannel)
{
  std::lock_guard<std::mutex> lock(m_mutex);

  return m_channels.GetChannel(channel, myChannel);
}

bool IptvSimple::GetChannel(unsigned int uniqueChannelId, iptvsimple::data::Channel& myChannel)
{
  std::lock_guard<std::mutex> lock(m_mutex);

  return m_channels.GetChannel(uniqueChannelId, myChannel);
}

/***************************************************************************
 * Channel Groups
 **************************************************************************/

PVR_ERROR IptvSimple::GetChannelGroupsAmount(int& amount)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  amount = m_channelGroups.GetChannelGroupsAmount();
  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR IptvSimple::GetChannelGroups(bool radio, kodi::addon::PVRChannelGroupsResultSet& results)
{
  std::lock_guard<std::mutex> lock(m_mutex);

  return m_channelGroups.GetChannelGroups(results, radio);
}

PVR_ERROR IptvSimple::GetChannelGroupMembers(const kodi::addon::PVRChannelGroup& group, kodi::addon::PVRChannelGroupMembersResultSet& results)
{
  std::lock_guard<std::mutex> lock(m_mutex);

  return m_channelGroups.GetChannelGroupMembers(group, results);
}

/***************************************************************************
 * EPG
 **************************************************************************/

PVR_ERROR IptvSimple::GetEPGForChannel(int channelUid, time_t start, time_t end, kodi::addon::PVREPGTagsResultSet& results)
{
  std::lock_guard<std::mutex> lock(m_mutex);

  return m_epg.GetEPGForChannel(channelUid, start, end, results);
}

PVR_ERROR IptvSimple::GetEPGTagStreamProperties(const kodi::addon::PVREPGTag& tag, std::vector<kodi::addon::PVRStreamProperty>& properties)
{
  Logger::Log(LEVEL_DEBUG, "%s - Tag startTime: %ld \tendTime: %ld", __FUNCTION__, tag.GetStartTime(), tag.GetEndTime());

  if (GetChannel(static_cast<int>(tag.GetUniqueChannelId()), m_currentChannel))
  {
    Logger::Log(LEVEL_DEBUG, "%s - GetPlayEpgAsLive is %s", __FUNCTION__, m_settings->CatchupPlayEpgAsLive() ? "enabled" : "disabled");

    std::map<std::string, std::string> catchupProperties;
    if (m_settings->CatchupPlayEpgAsLive() && (m_currentChannel.CatchupSupportsTimeshifting() || m_currentChannel.GetCatchupMode() == CatchupMode::VOD))
    {
      m_catchupController.ProcessEPGTagForTimeshiftedPlayback(tag, m_currentChannel, catchupProperties);
    }
    else
    {
      m_catchupController.ResetCatchupState(); // TODO: we need this currently until we have a way to know the stream stops.
      m_catchupController.ProcessEPGTagForVideoPlayback(tag, m_currentChannel, catchupProperties);
    }

    const std::string catchupUrl = m_catchupController.GetCatchupUrl(m_currentChannel);
    if (!catchupUrl.empty())
    {
      StreamUtils::SetAllStreamProperties(properties, m_currentChannel, catchupUrl, false, catchupProperties, m_settings);

      Logger::Log(LEVEL_INFO, "%s - EPG Catchup URL: %s", __FUNCTION__, WebUtils::RedactUrl(catchupUrl).c_str());
      return PVR_ERROR_NO_ERROR;
    }
  }

  return PVR_ERROR_FAILED;
}

PVR_ERROR IptvSimple::IsEPGTagPlayable(const kodi::addon::PVREPGTag& tag, bool& bIsPlayable)
{
  if (!m_settings->IsCatchupEnabled())
    return PVR_ERROR_NOT_IMPLEMENTED;

  const time_t now = std::time(nullptr);
  Channel channel{m_settings};

  // Get the channel and set the current tag on it if found
  bIsPlayable = GetChannel(static_cast<int>(tag.GetUniqueChannelId()), channel) &&
                m_settings->IsCatchupEnabled() && channel.IsCatchupSupported();

  if (channel.IgnoreCatchupDays())
  {
    // If we ignore catchup days then any tag can be played but only if it has a catchup ID
    bool hasCatchupId = false;
    EpgEntry* epgEntry = m_catchupController.GetEPGEntry(channel, tag.GetStartTime());
    if (epgEntry)
      hasCatchupId = !epgEntry->GetCatchupId().empty();

    bIsPlayable = bIsPlayable && hasCatchupId;
  }
  else
  {
    bIsPlayable = bIsPlayable &&
                  tag.GetStartTime() < now &&
                  tag.GetStartTime() >= (now - static_cast<time_t>(channel.GetCatchupDaysInSeconds())) &&
                  (!m_settings->CatchupOnlyOnFinishedProgrammes() || tag.GetEndTime() < now);
  }

  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR IptvSimple::SetEPGMaxPastDays(int epgMaxPastDays)
{
  m_epg.SetEPGMaxPastDays(epgMaxPastDays);
  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR IptvSimple::SetEPGMaxFutureDays(int epgMaxFutureDays)
{
  m_epg.SetEPGMaxFutureDays(epgMaxFutureDays);
  return PVR_ERROR_NO_ERROR;
}

/***************************************************************************
 * Media
 **************************************************************************/

PVR_ERROR IptvSimple::GetRecordingsAmount(bool deleted, int& amount)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (deleted)
    amount = 0;
  else
    amount = m_media.GetNumMedia();

  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR IptvSimple::GetRecordings(bool deleted, kodi::addon::PVRRecordingsResultSet& results)
{
  if (!deleted)
  {
    std::vector<kodi::addon::PVRRecording> media;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      m_media.GetMedia(media);
    }

    for (const auto& mediaTag : media)
      results.Add(mediaTag);

    Logger::Log(LEVEL_DEBUG, "%s - media available '%d'", __func__, media.size());
  }

  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR IptvSimple::GetRecordingStreamProperties(const kodi::addon::PVRRecording& recording, std::vector<kodi::addon::PVRStreamProperty>& properties)
{
  auto mediaEntry = m_media.GetMediaEntry(recording);
  std::string url = m_media.GetMediaEntryURL(recording);

  if (!mediaEntry.GetMediaEntryId().empty() && !url.empty())
  {
    url = StreamUtils::WebStreamExtractor(url, mediaEntry);
    StreamUtils::SetAllStreamProperties(properties, mediaEntry, url, m_settings);

    return PVR_ERROR_NO_ERROR;
  }

  return PVR_ERROR_SERVER_ERROR;
}

/***************************************************************************
 * Signal Status
 **************************************************************************/

PVR_ERROR IptvSimple::GetSignalStatus(int channelUid, kodi::addon::PVRSignalStatus& signalStatus)
{
  signalStatus.SetAdapterName("IPTV Simple Adapter 1");
  signalStatus.SetAdapterStatus("OK");

  return PVR_ERROR_NO_ERROR;
}

/***************************************************************************
 * Stream State
 **************************************************************************/

PVR_ERROR IptvSimple::StreamClosed()
{
  Logger::Log(LEVEL_INFO, "%s - Stream Closed", __FUNCTION__);

  return PVR_ERROR_NO_ERROR;
}

/***************************************************************************
 * InstanceSettings
 **************************************************************************/

ADDON_STATUS IptvSimple::SetInstanceSetting(const std::string& settingName, const kodi::addon::CSettingValue& settingValue)
{
  std::lock_guard<std::mutex> lock(m_mutex);

  // When a number of settings change set this on the first one so it can be picked up
  // in the process call for a reload of channels, groups and EPG.
  if (!m_reloadChannelsGroupsAndEPG)
    m_reloadChannelsGroupsAndEPG = true;

  return m_settings->SetSetting(settingName, settingValue);
}
