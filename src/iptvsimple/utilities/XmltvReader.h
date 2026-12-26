/*
 *  Copyright (C) 2005-2026 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#pragma once

#include <cstddef>
#include <functional>
#include <string>

namespace iptvsimple
{
namespace utilities
{

// Reads XMLTV data piece by piece and hands out the elements below <tv> one at
// a time. Guides can unpack to several hundred megabytes, too much to hold in
// memory on small devices. Supports plain, gzip, xz and tar data.
// Does not depend on Kodi so it can be tested on its own.
class XmltvReader
{
public:
  enum class Result
  {
    COMPLETE,
    STOPPED, // by the element function
    INVALID, // not XMLTV
    INCOMPLETE, // damaged or cut off, the elements before that were handed out
  };

  // Returns the number of bytes read, 0 at the end and less than 0 on errors
  using ReadFunction = std::function<long(char* buffer, size_t size)>;
  // Gets the XML text of one element, returns false to stop
  using ElementFunction = std::function<bool(const char* element, size_t length)>;

  static Result Read(const ReadFunction& read, const ElementFunction& onElement);

  static std::string Compress(const std::string& data);
  static bool Decompress(const std::string& compressed, size_t length, std::string& data);
};

} // namespace utilities
} // namespace iptvsimple
