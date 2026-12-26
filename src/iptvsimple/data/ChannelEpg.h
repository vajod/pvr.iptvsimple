/*
 *  Copyright (C) 2005-2021 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#pragma once

#include "../Channels.h"
#include "../Media.h"
#include "EpgEntry.h"

#include <functional>
#include <string>
#include <vector>

#include <pugixml.hpp>

namespace iptvsimple
{
  namespace data
  {
    struct DisplayNamePair
    {
      std::string m_displayName;
      std::string m_displayNameWithUnderscores;
    };

    class ChannelEpg
    {
    public:
      const std::string& GetId() const { return m_id; }
      void SetId(const std::string& value) { m_id = value; }

      const std::vector<DisplayNamePair>& GetDisplayNames() const { return m_displayNames; }
      void AddDisplayName(const std::string& value);
      std::string GetJoinedDisplayNames();

      const std::string& GetIconPath() const { return m_iconPath; }
      void SetIconPath(const std::string& value) { m_iconPath = value; }

      // Programmes are kept as compressed XML. All of them together would need
      // hundreds of megabytes, while only one channel is used at a time.
      bool HasProgrammes() const { return !m_packedProgrammes.empty() || !m_programmes.empty(); }
      void AddProgramme(const char* element, size_t length);
      void PackProgrammes();
      void PackProgrammesIfLarge();
      void ClearProgrammes();
      void ForEachProgramme(const std::function<void(const pugi::xml_node&)>& function) const;

      bool UpdateFrom(const pugi::xml_node& channelNode, iptvsimple::Channels& channels, iptvsimple::Media& media);
      bool CombineNamesAndIconPathFrom(const ChannelEpg& right);

    private:
      std::string m_id;
      std::vector<DisplayNamePair> m_displayNames;
      std::string m_iconPath;

      struct PackedProgrammes
      {
        std::string data;
        size_t length; // unpacked
      };
      std::vector<PackedProgrammes> m_packedProgrammes;
      std::string m_programmes; // not packed yet
    };
  } //namespace data
} //namespace iptvsimple
