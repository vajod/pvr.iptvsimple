/*
 *  Copyright (C) 2005-2026 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

// Standalone test, needs no Kodi:
//   g++ -std=c++17 -Isrc/iptvsimple/utilities tests/XmltvReaderTest.cpp src/iptvsimple/utilities/XmltvReader.cpp -lz -llzma -o xmltvtest && ./xmltvtest

#include "XmltvReader.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <lzma.h>
#include <zlib.h>

using namespace iptvsimple::utilities;
using Result = XmltvReader::Result;

#define CHECK(condition) \
  do \
  { \
    if (!(condition)) \
    { \
      std::printf("FAILED line %d: %s\n", __LINE__, #condition); \
      std::exit(1); \
    } \
  } while (false)

static Result Run(const std::string& data, std::vector<std::string>& elements, size_t step, size_t stopAfter = 0, bool failAtEnd = false)
{
  elements.clear();
  size_t pos = 0;
  return XmltvReader::Read(
      [&](char* buffer, size_t size) -> long
      {
        const size_t length = std::min({step, size, data.size() - pos});
        if (length == 0 && failAtEnd)
          return -1;
        std::memcpy(buffer, data.data() + pos, length);
        pos += length;
        return static_cast<long>(length);
      },
      [&](const char* element, size_t length)
      {
        elements.emplace_back(element, length);
        return stopAfter == 0 || elements.size() < stopAfter;
      });
}

static std::string Gzip(const std::string& data)
{
  z_stream stream{};
  CHECK(deflateInit2(&stream, 6, Z_DEFLATED, 16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK);
  std::string result(deflateBound(&stream, data.size()) + 64, '\0');
  stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));
  stream.avail_in = data.size();
  stream.next_out = reinterpret_cast<Bytef*>(&result[0]);
  stream.avail_out = result.size();
  CHECK(deflate(&stream, Z_FINISH) == Z_STREAM_END);
  result.resize(stream.total_out);
  deflateEnd(&stream);
  return result;
}

static std::string Xz(const std::string& data)
{
  std::string result(lzma_stream_buffer_bound(data.size()), '\0');
  size_t length = 0;
  CHECK(lzma_easy_buffer_encode(6, LZMA_CHECK_CRC64, nullptr, reinterpret_cast<const uint8_t*>(data.data()), data.size(),
                                reinterpret_cast<uint8_t*>(&result[0]), &length, result.size()) == LZMA_OK);
  result.resize(length);
  return result;
}

int main()
{
  const std::vector<std::string> expected = {
      "<channel id=\"a>b\"><display-name>One</display-name></channel>",
      "<channel id='2'/>",
      "<programme channel=\"a>b\" start=\"1\"><title>x &lt; y</title><desc><![CDATA[</programme> <b>]]></desc><!-- </programme> --><new/></programme>",
      "<programme channel=\"2\" start=\"2\"\n stop=\"3\" ><title/></programme>",
  };
  std::string xml = "\xEF\xBB\xBF<?xml version=\"1.0\"?>\n<!DOCTYPE tv [ <!ELEMENT tv (channel*)> ]>\n<!-- <tv> -->\n<tv name=\"x\">\n";
  for (const auto& element : expected)
    xml += "  " + element + "\n<!-- between -->";
  xml += "</tv>\n";

  std::vector<std::string> elements;
  const std::string half = xml.substr(0, xml.size() / 2);
  std::string tar(512, '\0');
  tar.replace(257, 5, "ustar");
  tar += xml + std::string(1024, '\0');

  for (const size_t step : {1, 2, 3, 7, 100, 1000000})
  {
    for (const std::string& data : {xml, Gzip(xml), Xz(xml), tar, Gzip(tar), Gzip(half) + Gzip(xml.substr(half.size())),
                                    Xz(half) + Xz(xml.substr(half.size())), Gzip(xml) + "trailing"})
    {
      CHECK(Run(data, elements, step) == Result::COMPLETE);
      CHECK(elements == expected);
    }

    // Cut off
    const std::string cut = xml.substr(0, xml.find("<title/>"));
    const std::vector<std::string> firstThree(expected.begin(), expected.begin() + 3);
    for (const std::string& data : {cut, Gzip(cut), Xz(cut)})
    {
      CHECK(Run(data, elements, step) == Result::INCOMPLETE);
      CHECK(elements == firstThree);
    }
    const std::string zipped = Gzip(xml);
    CHECK(Run(zipped.substr(0, zipped.size() / 2), elements, step) == Result::INCOMPLETE);
    const std::string xz = Xz(xml);
    CHECK(Run(xz.substr(0, xz.size() / 2), elements, step) == Result::INCOMPLETE || elements.empty());
    CHECK(Run(cut, elements, step, 0, true) == Result::INCOMPLETE);

    CHECK(Run(xml, elements, step, 2) == Result::STOPPED);
    CHECK(elements.size() == 2);
    CHECK(Run("<html><body>Not found</body></html>", elements, step) == Result::INVALID);
    CHECK(Run("Not found", elements, step) == Result::INVALID);
    CHECK(Run("", elements, step) == Result::INVALID);
    CHECK(Run("<tv/>", elements, step) == Result::COMPLETE);

    // Damaged content does not affect the next element
    CHECK(Run("<tv><programme><title>a</programme><programme>b</programme></tv>", elements, step) == Result::COMPLETE);
    CHECK(elements.size() == 2 && elements[1] == "<programme>b</programme>");
  }

  // Larger than the internal buffers
  std::string large = "<tv>";
  std::string expectedText;
  for (int i = 0; i < 20000; ++i)
  {
    const std::string element = "<programme n=\"" + std::to_string(i) + "\">" + std::string(i % 300, 'x') + "</programme>";
    large += element;
    expectedText += element;
  }
  large += "</tv>";
  for (const std::string& data : {large, Gzip(large), Xz(large)})
  {
    CHECK(Run(data, elements, 5000) == Result::COMPLETE);
    CHECK(elements.size() == 20000);
    std::string text;
    for (const auto& element : elements)
      text += element;
    CHECK(text == expectedText);
  }

  std::string unpacked;
  CHECK(XmltvReader::Decompress(XmltvReader::Compress(large), large.size(), unpacked) && unpacked == large);
  CHECK(!XmltvReader::Decompress("broken", 100, unpacked));

  std::printf("All tests passed\n");
}
