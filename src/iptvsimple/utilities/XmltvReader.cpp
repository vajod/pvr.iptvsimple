/*
 *  Copyright (C) 2005-2026 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#include "XmltvReader.h"

#include <algorithm>
#include <cstring>
#include <vector>

#include <lzma.h>
#include <zlib.h>

using namespace iptvsimple::utilities;

namespace
{
constexpr size_t CHUNK_SIZE = 64 * 1024;
constexpr size_t MAX_ELEMENT_SIZE = 8 * 1024 * 1024;
constexpr size_t TAR_HEADER_SIZE = 512;
constexpr size_t TAR_MAGIC_OFFSET = 257;

// Splits XML text into the elements below the root element
class Splitter
{
public:
  explicit Splitter(const XmltvReader::ElementFunction& onElement) : m_onElement(onElement) {}

  // Returns false once no more data is needed
  bool Add(const char* data, size_t length)
  {
    m_buffer.append(data, length);

    if (!m_started)
    {
      if (m_buffer.size() < TAR_HEADER_SIZE)
        return true;
      Start();
    }
    return Process();
  }

  XmltvReader::Result Finish()
  {
    if (!m_started)
    {
      Start();
      Process();
    }
    if (m_done)
      return m_result;
    return m_depth > 0 ? XmltvReader::Result::INCOMPLETE : XmltvReader::Result::INVALID;
  }

private:
  void Start()
  {
    m_started = true;
    if (m_buffer.size() >= TAR_HEADER_SIZE && m_buffer.compare(TAR_MAGIC_OFFSET, 5, "ustar") == 0)
      m_pos = TAR_HEADER_SIZE;
  }

  bool Done(XmltvReader::Result result)
  {
    m_done = true;
    m_result = result;
    return false;
  }

  bool Process()
  {
    if (m_done)
      return false;

    while (true)
    {
      const size_t tag = m_buffer.find('<', m_pos);
      if (tag == std::string::npos)
      {
        m_pos = m_buffer.size();
        break;
      }
      m_pos = tag;

      const size_t end = FindTagEnd(tag);
      if (end == std::string::npos)
        break; // needs more data

      if (!HandleTag(tag, end))
        return false;
      m_pos = end;
    }

    // Keep only what is still needed
    const size_t keep = m_depth > 1 ? std::min(m_elementStart, m_pos) : m_pos;
    if (m_buffer.size() - keep > MAX_ELEMENT_SIZE)
      return Done(m_depth > 0 ? XmltvReader::Result::INCOMPLETE : XmltvReader::Result::INVALID);
    m_buffer.erase(0, keep);
    m_pos -= keep;
    if (m_depth > 1)
      m_elementStart -= keep;
    return true;
  }

  size_t FindAfter(const char* text, size_t from) const
  {
    const size_t found = m_buffer.find(text, from);
    return found == std::string::npos ? found : found + std::strlen(text);
  }

  // Position after the tag, comment or section, npos if it is not complete
  size_t FindTagEnd(size_t tag) const
  {
    const size_t available = m_buffer.size() - tag;
    if (available < 2)
      return std::string::npos;

    if (m_buffer[tag + 1] == '?')
      return FindAfter("?>", tag + 2);

    if (m_buffer[tag + 1] == '!')
    {
      static const std::string COMMENT = "<!--";
      static const std::string CDATA = "<![CDATA[";
      if (m_buffer.compare(tag, COMMENT.size(), COMMENT) == 0)
        return FindAfter("-->", tag + COMMENT.size());
      if (m_buffer.compare(tag, CDATA.size(), CDATA) == 0)
        return FindAfter("]]>", tag + CDATA.size());
      if (available < CDATA.size())
        return std::string::npos;
    }

    // Quoted values and the brackets of a DOCTYPE can contain '>'
    char quote = 0;
    int brackets = 0;
    const bool declaration = m_buffer[tag + 1] == '!';
    for (size_t i = tag + 1; i < m_buffer.size(); ++i)
    {
      const char c = m_buffer[i];
      if (quote)
      {
        if (c == quote)
          quote = 0;
      }
      else if (c == '"' || c == '\'')
        quote = c;
      else if (declaration && c == '[')
        ++brackets;
      else if (declaration && c == ']')
        --brackets;
      else if (c == '>' && brackets <= 0)
        return i + 1;
    }
    return std::string::npos;
  }

  std::string GetName(size_t from, size_t end) const
  {
    const size_t nameEnd = m_buffer.find_first_of(" \t\r\n/>", from);
    return m_buffer.substr(from, std::min(nameEnd, end) - from);
  }

  bool HandleTag(size_t tag, size_t end)
  {
    const char type = m_buffer[tag + 1];
    if (type == '?' || type == '!')
      return true;

    if (type == '/')
    {
      // The end of the element itself always counts, so that one element with
      // broken content does not affect the ones after it
      if (m_depth > 1 && GetName(tag + 2, end) == m_elementName)
        m_depth = 2;

      --m_depth;
      if (m_depth == 0)
        return Done(XmltvReader::Result::COMPLETE);
      return m_depth != 1 || HandOut(end);
    }

    const bool empty = m_buffer[end - 2] == '/';
    if (m_depth == 0)
    {
      if (GetName(tag + 1, end) != "tv")
        return Done(XmltvReader::Result::INVALID);
      if (empty)
        return Done(XmltvReader::Result::COMPLETE);
    }
    else if (m_depth == 1)
    {
      m_elementStart = tag;
      if (empty)
        return HandOut(end);
      m_elementName = GetName(tag + 1, end);
    }

    if (!empty)
      ++m_depth;
    return true;
  }

  bool HandOut(size_t end)
  {
    if (!m_onElement(m_buffer.data() + m_elementStart, end - m_elementStart))
      return Done(XmltvReader::Result::STOPPED);
    return true;
  }

  const XmltvReader::ElementFunction& m_onElement;
  std::string m_buffer;
  std::string m_elementName;
  size_t m_pos = 0;
  size_t m_elementStart = 0;
  int m_depth = 0;
  bool m_started = false;
  bool m_done = false;
  XmltvReader::Result m_result = XmltvReader::Result::INVALID;
};

// Each unpacker returns false if the data is damaged or cut off. The first
// piece of data is already in the input buffer.
bool ReadGzip(const XmltvReader::ReadFunction& read, std::vector<char>& input, long length, Splitter& splitter)
{
  z_stream stream{};
  if (inflateInit2(&stream, 16 + MAX_WBITS) != Z_OK)
    return false;

  std::vector<char> output(CHUNK_SIZE);
  bool ok = false;
  bool ended = false; // at the end of a gzip member, more may follow
  for (; length > 0; length = read(input.data(), input.size()))
  {
    stream.next_in = reinterpret_cast<Bytef*>(input.data());
    stream.avail_in = static_cast<uInt>(length);
    do
    {
      if (ended)
      {
        if (stream.avail_in == 0)
          break;
        if (*stream.next_in != 0x1F || inflateReset(&stream) != Z_OK)
        {
          inflateEnd(&stream);
          return true; // ignore anything else after the data
        }
        ended = false;
      }

      stream.next_out = reinterpret_cast<Bytef*>(output.data());
      stream.avail_out = static_cast<uInt>(output.size());
      const int status = inflate(&stream, Z_NO_FLUSH);
      if (status != Z_OK && status != Z_STREAM_END && status != Z_BUF_ERROR)
      {
        inflateEnd(&stream);
        return false;
      }
      if (!splitter.Add(output.data(), output.size() - stream.avail_out))
      {
        inflateEnd(&stream);
        return true;
      }
      ended = status == Z_STREAM_END;
      ok = ended;
    } while (stream.avail_in > 0 || stream.avail_out == 0);
  }
  inflateEnd(&stream);
  return ok && length == 0;
}

bool ReadXz(const XmltvReader::ReadFunction& read, std::vector<char>& input, long length, Splitter& splitter)
{
  lzma_stream stream = LZMA_STREAM_INIT;
  if (lzma_stream_decoder(&stream, UINT64_MAX, LZMA_TELL_UNSUPPORTED_CHECK | LZMA_CONCATENATED) != LZMA_OK)
    return false;

  std::vector<char> output(CHUNK_SIZE);
  lzma_ret status = LZMA_OK;
  bool more = true;
  while (more && status == LZMA_OK && length >= 0)
  {
    stream.next_in = reinterpret_cast<const uint8_t*>(input.data());
    stream.avail_in = static_cast<size_t>(length);
    do
    {
      stream.next_out = reinterpret_cast<uint8_t*>(output.data());
      stream.avail_out = output.size();
      status = lzma_code(&stream, length > 0 ? LZMA_RUN : LZMA_FINISH);
      if (status != LZMA_OK && status != LZMA_STREAM_END)
        break;
      more = splitter.Add(output.data(), output.size() - stream.avail_out);
    } while (more && status == LZMA_OK && (stream.avail_in > 0 || stream.avail_out == 0 || length == 0));

    if (more && status == LZMA_OK)
      length = read(input.data(), input.size());
  }
  lzma_end(&stream);
  return !more || status == LZMA_STREAM_END;
}

bool ReadPlain(const XmltvReader::ReadFunction& read, std::vector<char>& input, long length, Splitter& splitter)
{
  for (; length > 0; length = read(input.data(), input.size()))
  {
    if (!splitter.Add(input.data(), static_cast<size_t>(length)))
      return true;
  }
  return length == 0;
}

} // unnamed namespace

XmltvReader::Result XmltvReader::Read(const ReadFunction& read, const ElementFunction& onElement)
{
  std::vector<char> input(CHUNK_SIZE);

  // The type is detected from the first bytes
  long length = 0;
  while (length < 6)
  {
    const long received = read(input.data() + length, input.size() - static_cast<size_t>(length));
    if (received < 0)
      return Result::INCOMPLETE;
    if (received == 0)
      break;
    length += received;
  }

  Splitter splitter(onElement);
  bool ok = false;
  if (length >= 3 && std::memcmp(input.data(), "\x1F\x8B\x08", 3) == 0)
    ok = ReadGzip(read, input, length, splitter);
  else if (length >= 6 && std::memcmp(input.data(), "\xFD" "7zXZ\0", 6) == 0)
    ok = ReadXz(read, input, length, splitter);
  else
    ok = ReadPlain(read, input, length, splitter);

  const Result result = splitter.Finish();
  return ok || result == Result::STOPPED || result == Result::COMPLETE ? result : Result::INCOMPLETE;
}

std::string XmltvReader::Compress(const std::string& data)
{
  uLongf length = compressBound(static_cast<uLong>(data.size()));
  std::string buffer(length, '\0');
  if (compress2(reinterpret_cast<Bytef*>(&buffer[0]), &length, reinterpret_cast<const Bytef*>(data.data()),
                static_cast<uLong>(data.size()), Z_BEST_SPEED) != Z_OK)
    return {};
  return std::string(buffer.data(), length); // without the unused space
}

bool XmltvReader::Decompress(const std::string& compressed, size_t length, std::string& data)
{
  data.resize(length);
  uLongf size = static_cast<uLongf>(length);
  return length > 0 &&
         uncompress(reinterpret_cast<Bytef*>(&data[0]), &size, reinterpret_cast<const Bytef*>(compressed.data()),
                    static_cast<uLong>(compressed.size())) == Z_OK &&
         size == length;
}
