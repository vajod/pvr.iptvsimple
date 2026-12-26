/*
 *  Copyright (C) 2005-2021 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#include "Epg.h"

#include "utilities/FileUtils.h"
#include "utilities/Logger.h"
#include "utilities/WebUtils.h"
#include "utilities/XMLUtils.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <new>
#include <regex>
#include <thread>
#include <unordered_map>

#include <kodi/tools/StringUtils.h>
#include <pugixml.hpp>

using namespace kodi::tools;
using namespace iptvsimple;
using namespace iptvsimple::data;
using namespace iptvsimple::utilities;
using namespace pugi;

Epg::Epg(kodi::addon::CInstancePVRClient* client, Channels& channels, Media& media, std::shared_ptr<InstanceSettings>& settings)
  : m_lastStart(0), m_lastEnd(0), m_channels(channels), m_media(media), m_client(client), m_settings(settings)
{
  FileUtils::CopyDirectory(FileUtils::GetResourceDataPath() + GENRE_DIR, GENRE_ADDON_DATA_BASE_DIR, true);

  if (!FileUtils::FileExists(DEFAULT_GENRE_TEXT_MAP_FILE))
  {
    MoveOldGenresXMLFileToNewLocation();
  }

  m_media.SetGenreMappings(m_genreMappings);
}

bool Epg::Init(int epgMaxPastDays, int epgMaxFutureDays)
{
  m_xmltvLocation = m_settings->GetEpgLocation();
  m_epgTimeShift = m_settings->GetEpgTimeshiftSecs();
  m_tsOverride = m_settings->GetTsOverride();

  SetEPGMaxPastDays(epgMaxPastDays);
  SetEPGMaxFutureDays(epgMaxFutureDays);

  if (m_settings->IsCatchupEnabled() || m_settings->IsMediaEnabled())
  {
    // Kodi may not load the data on each startup so we need to make sure it's loaded whether
    // or not kodi considers it necessary when either 1) we need the EPG logos or 2) for
    // catchup we need a local store of the EPG data
    time_t now = std::time(nullptr);
    LoadEPG(now - m_epgMaxPastDaysSeconds, now + m_epgMaxFutureDaysSeconds + WINDOW_MARGIN_SECS);
    MergeEpgDataIntoMedia();
  }

  return true;
}

void Epg::Clear()
{
  ClearChannelEpgs();
  m_genreMappings.clear();
}

void Epg::SetEPGMaxPastDays(int epgMaxPastDays)
{
  m_epgMaxPastDays = epgMaxPastDays;

  if (m_epgMaxPastDays > EPG_TIMEFRAME_UNLIMITED)
    m_epgMaxPastDaysSeconds = m_epgMaxPastDays * 24 * 60 * 60;
  else
    m_epgMaxPastDaysSeconds = DEFAULT_EPG_MAX_DAYS * 24 * 60 * 60;
}

void Epg::SetEPGMaxFutureDays(int epgMaxFutureDays)
{
  m_epgMaxFutureDays = epgMaxFutureDays;

  if (m_epgMaxFutureDays > EPG_TIMEFRAME_UNLIMITED)
    m_epgMaxFutureDaysSeconds = m_epgMaxFutureDays * 24 * 60 * 60;
  else
    m_epgMaxFutureDaysSeconds = DEFAULT_EPG_MAX_DAYS * 24 * 60 * 60;
}

bool Epg::LoadEPG(time_t epgWindowStart, time_t epgWindowEnd)
{
  try
  {
    return LoadXMLTV(epgWindowStart, epgWindowEnd);
  }
  catch (const std::bad_alloc&)
  {
    // Better no guide than taking Kodi down
    ClearChannelEpgs();
    Logger::Log(LEVEL_ERROR, "%s - Not enough memory for the EPG. EPG not loaded.", __FUNCTION__);
    return false;
  }
}

bool Epg::LoadXMLTV(time_t epgWindowStart, time_t epgWindowEnd)
{
  auto started = std::chrono::high_resolution_clock::now();
  Logger::Log(LEVEL_DEBUG, "%s - EPG Load Start", __FUNCTION__);

  if (m_xmltvLocation.empty())
  {
    Logger::Log(LEVEL_INFO, "%s - EPG file path is not configured. EPG not loaded.", __FUNCTION__);
    return false;
  }

  kodi::vfs::CFile file;
  if (!OpenXMLTVFileWithRetries(file))
    return false;

  ClearChannelEpgs();
  m_loadedWindowStart = epgWindowStart;
  m_loadedWindowEnd = epgWindowEnd;
  SetShiftTimes();

  int programmes = 0;
  bool channelsAfterProgrammes = false;
  XmltvReader::Result result = ReadXMLTV(file, true, true, programmes, channelsAfterProgrammes);

  if (channelsAfterProgrammes && result == XmltvReader::Result::COMPLETE)
  {
    // Programmes may have been skipped because their channel was not known yet
    file.Close();
    if (OpenXMLTVFileWithRetries(file))
    {
      for (auto& channelEpg : m_channelEpgs)
        channelEpg.ClearProgrammes();
      programmes = 0;
      result = ReadXMLTV(file, false, true, programmes, channelsAfterProgrammes);
    }
  }
  file.Close();

  for (auto& channelEpg : m_channelEpgs)
    channelEpg.PackProgrammes();

  if (result == XmltvReader::Result::INVALID)
  {
    Logger::Log(LEVEL_ERROR, "%s - Invalid EPG file '%s': unable to parse file.", __FUNCTION__, WebUtils::RedactUrl(m_xmltvLocation).c_str());
    return false;
  }
  if (result == XmltvReader::Result::INCOMPLETE)
    Logger::Log(LEVEL_ERROR, "%s - EPG file '%s' is damaged or incomplete, using the part that could be read.", __FUNCTION__, WebUtils::RedactUrl(m_xmltvLocation).c_str());

  if (m_channelEpgs.empty())
  {
    Logger::Log(LEVEL_ERROR, "%s - EPG channels not found.", __FUNCTION__);
    return false;
  }

  Logger::Log(LEVEL_INFO, "%s - Loaded '%d' EPG channels.", __FUNCTION__, static_cast<int>(m_channelEpgs.size()));
  Logger::Log(LEVEL_INFO, "%s - Loaded '%d' EPG entries.", __FUNCTION__, programmes);

  LoadGenres();

  if (m_settings->GetEpgLogosMode() != EpgLogosMode::IGNORE_XMLTV)
    ApplyChannelsLogosFromEPG();

  int milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::high_resolution_clock::now() - started).count();

  Logger::Log(LEVEL_INFO, "%s - EPG Loaded - %d (ms)", __FUNCTION__, milliseconds);

  m_loaded = true;
  m_loadedTime = std::chrono::steady_clock::now();
  return true;
}

bool Epg::OpenXMLTVFileWithRetries(kodi::vfs::CFile& file)
{
  // Cache is only allowed if refresh mode is disabled
  const bool useEPGCache = m_settings->GetM3URefreshMode() != RefreshMode::DISABLED ? false : m_settings->UseEPGCache();

  for (int count = 1; count <= 3; ++count) // max 3 tries
  {
    if (FileUtils::OpenCachedFile(m_settings, m_settings->GetXMLTVCacheFilename(), m_xmltvLocation, file, useEPGCache))
      return true;

    Logger::Log(LEVEL_ERROR, "%s - Unable to load EPG file '%s':  file is missing or empty. :%dth try.", __FUNCTION__, WebUtils::RedactUrl(m_xmltvLocation).c_str(), count);

    if (count < 3)
      std::this_thread::sleep_for(std::chrono::seconds(2)); // sleep 2 sec before next try.
  }

  Logger::Log(LEVEL_ERROR, "%s - Unable to load EPG file '%s':  file is missing or empty. After 3 tries.", __FUNCTION__, WebUtils::RedactUrl(m_xmltvLocation).c_str());
  return false;
}

XmltvReader::Result Epg::ReadXMLTV(kodi::vfs::CFile& file, bool readChannels, bool readProgrammes, int& programmes, bool& channelsAfterProgrammes)
{
  // Channels can be combined with ones found earlier and are looked up for every programme
  std::unordered_map<std::string, size_t> channelIndex;
  const auto indexKey = [this](std::string id)
  {
    if (m_settings->IgnoreCaseForEpgChannelIds())
      StringUtils::ToLower(id);
    return id;
  };
  for (size_t i = 0; i < m_channelEpgs.size(); ++i)
    channelIndex.emplace(indexKey(m_channelEpgs[i].GetId()), i);

  bool haveProgrammes = false;
  size_t currentChannel = std::string::npos;
  xml_document xmlDoc;

  return XmltvReader::Read(
      [&file](char* buffer, size_t size) { return static_cast<long>(file.Read(buffer, size)); },
      [&](const char* element, size_t length)
      {
        const bool isProgramme = length > 10 && std::strncmp(element, "<programme", 10) == 0;
        const bool isChannel = length > 8 && std::strncmp(element, "<channel", 8) == 0;
        if ((!isProgramme || !readProgrammes) && (!isChannel || !readChannels))
          return true;

        // One damaged element should not prevent loading the others
        if (!xmlDoc.load_buffer(element, length, parse_default, encoding_utf8))
          return true;

        if (const auto channelNode = xmlDoc.child("channel"))
        {
          channelsAfterProgrammes = channelsAfterProgrammes || haveProgrammes;

          ChannelEpg channelEpg;
          if (!channelEpg.UpdateFrom(channelNode, m_channels, m_media))
            return true;

          const auto [existing, isNew] = channelIndex.emplace(indexKey(channelEpg.GetId()), m_channelEpgs.size());
          if (isNew)
          {
            Logger::Log(LEVEL_DEBUG, "%s - Loaded channel EPG with id '%s' with display names: '%s'", __FUNCTION__, channelEpg.GetId().c_str(), channelEpg.GetJoinedDisplayNames().c_str());
            m_channelEpgs.emplace_back(std::move(channelEpg));
          }
          else if (m_channelEpgs[existing->second].CombineNamesAndIconPathFrom(channelEpg))
          {
            Logger::Log(LEVEL_DEBUG, "%s - Combined channel EPG with id '%s' now has display names: '%s'", __FUNCTION__, channelEpg.GetId().c_str(), channelEpg.GetJoinedDisplayNames().c_str());
          }
        }
        else if (const auto programmeNode = xmlDoc.child("programme"))
        {
          haveProgrammes = true;

          std::string id;
          if (!GetAttributeValue(programmeNode, "channel", id))
            return true;

          const auto channel = channelIndex.find(indexKey(id));
          if (channel == channelIndex.end() ||
              !EpgEntry::IsInWindow(programmeNode, static_cast<int>(m_loadedWindowStart), static_cast<int>(m_loadedWindowEnd), m_minShiftTime, m_maxShiftTime))
            return true;

          // Programmes mostly come sorted by channel, so the previous one is probably done
          if (channel->second != currentChannel && currentChannel != std::string::npos)
            m_channelEpgs[currentChannel].PackProgrammesIfLarge();
          currentChannel = channel->second;

          m_channelEpgs[currentChannel].AddProgramme(element, length);
          ++programmes;
        }
        return true;
      });
}

void Epg::SetShiftTimes()
{
  m_minShiftTime = m_epgTimeShift;
  m_maxShiftTime = m_epgTimeShift;
  if (!m_tsOverride)
  {
    m_minShiftTime = SECONDS_IN_DAY;
    m_maxShiftTime = -SECONDS_IN_DAY;

    for (const auto& channel : m_channels.GetChannelsList())
    {
      m_minShiftTime = std::min(m_minShiftTime, channel.GetTvgShift() + m_epgTimeShift);
      m_maxShiftTime = std::max(m_maxShiftTime, channel.GetTvgShift() + m_epgTimeShift);
    }

    for (const auto& mediaEntry : m_media.GetMediaEntryList())
    {
      m_minShiftTime = std::min(m_minShiftTime, mediaEntry.GetTvgShift() + m_epgTimeShift);
      m_maxShiftTime = std::max(m_maxShiftTime, mediaEntry.GetTvgShift() + m_epgTimeShift);
    }
  }
}

void Epg::ClearChannelEpgs()
{
  m_loaded = false;
  m_unpackedChannel = nullptr;
  m_unpackedEntries.clear();
  m_channelEpgs.clear();
}

std::map<time_t, EpgEntry>& Epg::GetEpgEntries(const ChannelEpg& channelEpg) const
{
  if (m_unpackedChannel == &channelEpg)
    return m_unpackedEntries;

  m_unpackedChannel = nullptr;
  m_unpackedEntries.clear();

  channelEpg.ForEachProgramme(
      [&](const xml_node& programmeNode)
      {
        EpgEntry entry{m_settings};
        if (entry.UpdateFrom(programmeNode, channelEpg.GetId(), static_cast<int>(m_loadedWindowStart), static_cast<int>(m_loadedWindowEnd), m_minShiftTime, m_maxShiftTime))
          m_unpackedEntries[entry.GetStartTime()] = std::move(entry);
      });

  m_unpackedChannel = &channelEpg;
  return m_unpackedEntries;
}

void Epg::ReloadEPG()
{
  m_xmltvLocation = m_settings->GetEpgLocation();
  m_epgTimeShift = m_settings->GetEpgTimeshiftSecs();
  m_tsOverride = m_settings->GetTsOverride();
  m_lastStart = 0;
  m_lastEnd = 0;

  Clear();

  const time_t now = std::time(nullptr);
  if (LoadEPG(now - m_epgMaxPastDaysSeconds, now + m_epgMaxFutureDaysSeconds + WINDOW_MARGIN_SECS))
  {
    MergeEpgDataIntoMedia();

    for (const auto& myChannel : m_channels.GetChannelsList())
      m_client->TriggerEpgUpdate(myChannel.GetUniqueId());

    m_client->TriggerRecordingUpdate();
  }
}

PVR_ERROR Epg::GetEPGForChannel(int channelUid, time_t epgWindowStart, time_t epgWindowEnd, kodi::addon::PVREPGTagsResultSet& results)
{
  for (const auto& myChannel : m_channels.GetChannelsList())
  {
    if (myChannel.GetUniqueId() != channelUid)
      continue;

    if (epgWindowStart > m_lastStart || epgWindowEnd > m_lastEnd)
    {
      // reload EPG for new time interval only, unless it was only just loaded at startup
      const bool justLoaded = m_loaded && std::chrono::steady_clock::now() - m_loadedTime < std::chrono::minutes(30) &&
                              m_loadedWindowStart <= epgWindowStart && m_loadedWindowEnd >= epgWindowEnd;
      if (!justLoaded)
        LoadEPG(epgWindowStart, epgWindowEnd);
      {
        MergeEpgDataIntoMedia();

        // doesn't matter is epg loaded or not we shouldn't try to load it for same interval
        m_lastStart = static_cast<int>(epgWindowStart);
        m_lastEnd = static_cast<int>(epgWindowEnd);
      }
    }

    ChannelEpg* channelEpg = FindEpgForChannel(myChannel);
    if (!channelEpg || !channelEpg->HasProgrammes())
      return PVR_ERROR_NO_ERROR;

    int shift = GetEPGTimezoneShiftSecs(myChannel);

    for (auto& epgEntryPair : GetEpgEntries(*channelEpg))
    {
      auto& epgEntry = epgEntryPair.second;
      if ((epgEntry.GetEndTime() + shift) < epgWindowStart)
        continue;

      kodi::addon::PVREPGTag tag;

      epgEntry.UpdateTo(tag, channelUid, shift, m_genreMappings);

      results.Add(tag);

      if ((epgEntry.GetStartTime() + shift) > epgWindowEnd)
        break;
    }

    return PVR_ERROR_NO_ERROR;
  }

  return PVR_ERROR_NO_ERROR;
}

namespace
{
  bool TvgIdMatchesCaseOrNoCase(const std::string& idOne, const std::string& idTwo, bool ignoreCaseForEpgChannelIds)
  {
    if (ignoreCaseForEpgChannelIds)
      return StringUtils::EqualsNoCase(idOne, idTwo);
    else
      return idOne == idTwo;
  }
}

ChannelEpg* Epg::FindEpgForChannel(const std::string& id) const
{
  for (auto& myChannelEpg : m_channelEpgs)
  {
    if (TvgIdMatchesCaseOrNoCase(myChannelEpg.GetId(), id, m_settings->IgnoreCaseForEpgChannelIds()))
      return const_cast<ChannelEpg*>(&myChannelEpg);
  }

  return nullptr;
}

ChannelEpg* Epg::FindEpgForChannel(const Channel& channel) const
{
  for (auto& myChannelEpg : m_channelEpgs)
  {
    if (TvgIdMatchesCaseOrNoCase(myChannelEpg.GetId(), channel.GetTvgId(), m_settings->IgnoreCaseForEpgChannelIds()))
      return const_cast<ChannelEpg*>(&myChannelEpg);
  }

  for (auto& myChannelEpg : m_channelEpgs)
  {
    for (const DisplayNamePair& displayNamePair : myChannelEpg.GetDisplayNames())
    {
      if (StringUtils::EqualsNoCase(displayNamePair.m_displayNameWithUnderscores, channel.GetTvgName()) ||
          StringUtils::EqualsNoCase(displayNamePair.m_displayName, channel.GetTvgName()))
        return const_cast<ChannelEpg*>(&myChannelEpg);
    }
  }

  for (auto& myChannelEpg : m_channelEpgs)
  {
    for (const DisplayNamePair& displayNamePair : myChannelEpg.GetDisplayNames())
    {
      if (StringUtils::EqualsNoCase(displayNamePair.m_displayName, channel.GetChannelName()))
        return const_cast<ChannelEpg*>(&myChannelEpg);
    }
  }

  return nullptr;
}

ChannelEpg* Epg::FindEpgForMediaEntry(const MediaEntry& mediaEntry) const
{
  for (auto& myChannelEpg : m_channelEpgs)
  {
    if (TvgIdMatchesCaseOrNoCase(myChannelEpg.GetId(), mediaEntry.GetTvgId(), m_settings->IgnoreCaseForEpgChannelIds()))
      return const_cast<ChannelEpg*>(&myChannelEpg);
  }

  for (auto& myChannelEpg : m_channelEpgs)
  {
    for (const DisplayNamePair& displayNamePair : myChannelEpg.GetDisplayNames())
    {
      if (StringUtils::EqualsNoCase(displayNamePair.m_displayNameWithUnderscores, mediaEntry.GetTvgName()) ||
          StringUtils::EqualsNoCase(displayNamePair.m_displayName, mediaEntry.GetTvgName()))
        return const_cast<ChannelEpg*>(&myChannelEpg);
    }
  }

  // Note that prior to merging EPG data a media entries title will be the same a a channels name.
  for (auto& myChannelEpg : m_channelEpgs)
  {
    for (const DisplayNamePair& displayNamePair : myChannelEpg.GetDisplayNames())
    {
      if (StringUtils::EqualsNoCase(displayNamePair.m_displayName, mediaEntry.GetM3UName()))
        return const_cast<ChannelEpg*>(&myChannelEpg);
    }
  }

  return nullptr;
}

void Epg::ApplyChannelsLogosFromEPG()
{
  bool updated = false;

  for (const auto& channel : m_channels.GetChannelsList())
  {
    const ChannelEpg* channelEpg = FindEpgForChannel(channel);
    if (!channelEpg || channelEpg->GetIconPath().empty())
      continue;

    // 1 - prefer icon from playlist
    if (!channel.GetIconPath().empty() && m_settings->GetEpgLogosMode() == EpgLogosMode::PREFER_M3U)
      continue;

    // 2 - prefer icon from epg
    if (!channelEpg->GetIconPath().empty() && m_settings->GetEpgLogosMode() == EpgLogosMode::PREFER_XMLTV)
    {
      m_channels.GetChannel(channel.GetUniqueId())->SetIconPath(channelEpg->GetIconPath());
      updated = true;
    }
  }

  if (updated)
    m_client->TriggerChannelUpdate();
}

bool Epg::LoadGenres()
{
  if (!FileUtils::FileExists(m_settings->GetGenresLocation()))
    return false;

  std::string data;
  FileUtils::GetFileContents(m_settings->GetGenresLocation(), data);

  if (data.empty())
    return false;

  m_genreMappings.clear();

  char* buffer = &(data[0]);
  xml_document xmlDoc;
  xml_parse_result result = xmlDoc.load_string(buffer);

  if (!result)
  {
    std::string errorString;
    int offset = GetParseErrorString(buffer, result.offset, errorString);
    Logger::Log(LEVEL_ERROR, "%s - Unable parse EPG XML: %s, offset: %d: \n[ %s \n]", __FUNCTION__, result.description(), offset, errorString.c_str());
    return false;
  }

  const auto& rootElement = xmlDoc.child("genres");
  if (!rootElement)
    return false;

  for (const auto& genreNode : rootElement.children("genre"))
  {
    EpgGenre genreMapping;

    if (genreMapping.UpdateFrom(genreNode))
      m_genreMappings.emplace_back(genreMapping);
  }

  xmlDoc.reset();

  if (!m_genreMappings.empty())
    Logger::Log(LEVEL_INFO, "%s - Loaded %d genres", __FUNCTION__, m_genreMappings.size());

  return true;
}

void Epg::MoveOldGenresXMLFileToNewLocation()
{
  //If we don't have a genres.xml file yet copy it if it exists in any of the other old locations.
  //If not copy a placeholder file that allows the settings dialog to function.
  if (FileUtils::FileExists(ADDON_DATA_BASE_DIR + "/" + GENRES_MAP_FILENAME))
    FileUtils::CopyFile(ADDON_DATA_BASE_DIR + "/" + GENRES_MAP_FILENAME, DEFAULT_GENRE_TEXT_MAP_FILE);
  else if (FileUtils::FileExists(FileUtils::GetSystemAddonPath() + "/" + GENRES_MAP_FILENAME))
    FileUtils::CopyFile(FileUtils::GetSystemAddonPath() + "/" + GENRES_MAP_FILENAME, DEFAULT_GENRE_TEXT_MAP_FILE);
  else
    FileUtils::CopyFile(FileUtils::GetResourceDataPath() + "/" + GENRES_MAP_FILENAME, DEFAULT_GENRE_TEXT_MAP_FILE);

  FileUtils::DeleteFile(ADDON_DATA_BASE_DIR + "/" + GENRES_MAP_FILENAME.c_str());
  FileUtils::DeleteFile(FileUtils::GetSystemAddonPath() + "/" + GENRES_MAP_FILENAME.c_str());
}

EpgEntry* Epg::GetLiveEPGEntry(const Channel& myChannel) const
{
  return GetEPGEntry(myChannel, time(nullptr));
}

EpgEntry* Epg::GetEPGEntry(const Channel& myChannel, time_t lookupTime) const
{
  ChannelEpg* channelEpg = FindEpgForChannel(myChannel);
  if (!channelEpg || !channelEpg->HasProgrammes())
    return nullptr;

  int shift = GetEPGTimezoneShiftSecs(myChannel);

  for (auto& epgEntryPair : GetEpgEntries(*channelEpg))
  {
    auto& epgEntry = epgEntryPair.second;
    time_t startTime = epgEntry.GetStartTime() + shift;
    time_t endTime = epgEntry.GetEndTime() + shift;
    if (startTime <= lookupTime && endTime > lookupTime)
      return &epgEntry;
    else if (startTime > lookupTime)
      break;
  }

  return nullptr;
}

int Epg::GetEPGTimezoneShiftSecs(const Channel& myChannel) const
{
  return m_tsOverride ? m_epgTimeShift : myChannel.GetTvgShift() + m_epgTimeShift;
}

void Epg::MergeEpgDataIntoMedia()
{
  for (auto& mediaEntry : m_media.GetMediaEntryList())
  {
    ChannelEpg* channelEpg = FindEpgForMediaEntry(mediaEntry);

    // If we have a channel EPG with entries for this media entry
    // then return the first entry as matching. This is a common pattern
    // for channel that only contain a single media item.
    if (channelEpg && !GetEpgEntries(*channelEpg).empty())
      mediaEntry.UpdateFrom(GetEpgEntries(*channelEpg).begin()->second, m_genreMappings);
  }
}