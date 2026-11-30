#include "hrit_dcs.h"

#include <cstdio>
#include <cstring>
#include <ctime>

namespace dcs {
namespace hrit {

namespace {

const size_t kFileHeader = 64;
const size_t kDcpHeader = 36;     // after BLK_ID and BLK_LNG
const size_t kMissedHeader = 24;

uint16_t le16(const uint8_t* p) {
  return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
}

uint32_t le24(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16);
}

uint32_t le32(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
    (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

std::string trim(const uint8_t* p, size_t n) {
  std::string s(reinterpret_cast<const char*>(p), n);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\0')) {
    s.pop_back();
  }
  return s;
}

int baudFromFlags(uint8_t f) {
  switch (f & 0x07) {
  case 1: return 100;
  case 2: return 300;
  case 3: return 1200;
  default: return 0;
  }
}

void decodeChannel(const uint8_t* p, Message& m) {
  uint16_t v = le16(p);
  m.channel = v & 0x03ff;
  m.spacecraft = (v >> 12) & 0x0f;
}

} // namespace

uint32_t crc32(const uint8_t* buf, size_t len) {
  static uint32_t table[256];
  static bool init = false;
  if (!init) {
    for (uint32_t i = 0; i < 256; i++) {
      uint32_t c = i;
      for (int k = 0; k < 8; k++) {
        c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
      }
      table[i] = c;
    }
    init = true;
  }
  uint32_t c = 0xffffffffu;
  for (size_t i = 0; i < len; i++) {
    c = table[(c ^ buf[i]) & 0xff] ^ (c >> 8);
  }
  return c ^ 0xffffffffu;
}

uint16_t crc16(const uint8_t* buf, size_t len) {
  // CRC-16/CCITT-FALSE: G(x) = x^16 + x^12 + x^5 + 1, initial 0xFFFF
  uint16_t c = 0xffff;
  for (size_t i = 0; i < len; i++) {
    c ^= uint16_t(buf[i]) << 8;
    for (int k = 0; k < 8; k++) {
      c = (c & 0x8000) ? uint16_t((c << 1) ^ 0x1021) : uint16_t(c << 1);
    }
  }
  return c;
}

std::string bcdTime(const uint8_t* p) {
  int d[14];
  for (int i = 0; i < 7; i++) {
    d[2 * i] = p[i] & 0x0f;
    d[2 * i + 1] = p[i] >> 4;
  }
  for (int i = 0; i < 14; i++) {
    if (d[i] > 9) {
      return "";
    }
  }
  int ms = d[2] * 100 + d[1] * 10 + d[0];
  int sec = d[4] * 10 + d[3];
  int min = d[6] * 10 + d[5];
  int hour = d[8] * 10 + d[7];
  int doy = d[11] * 100 + d[10] * 10 + d[9];
  int year = 2000 + d[13] * 10 + d[12];
  if (doy < 1 || doy > 366 || hour > 23 || min > 59 || sec > 60) {
    return "";
  }

  // Day of year to month/day without depending on the local time zone
  static const int mdays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
  int month = 0;
  int day = doy;
  while (month < 12) {
    int n = mdays[month] + (month == 1 && leap ? 1 : 0);
    if (day <= n) {
      break;
    }
    day -= n;
    month++;
  }
  if (month == 12) {
    return "";
  }

  char out[32];
  snprintf(out, sizeof(out), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
           year, month + 1, day, hour, min, sec, ms);
  return out;
}

std::string Message::addressHex() const {
  char out[9];
  snprintf(out, sizeof(out), "%08X", address);
  return out;
}

std::string Message::spacecraftName() const {
  switch (spacecraft) {
  case 1: return "GOES-East";
  case 2: return "GOES-West";
  case 3: return "GOES-Central";
  case 4: return "GOES-Test";
  default: return "";
  }
}

std::string Message::sourceName() const {
  static const struct { const char* code; const char* name; } kSources[] = {
    {"UP", "NOAA WCDA Prime, Wallops Island VA"},
    {"UB", "NOAA WCDA Backup, Wallops Island VA"},
    {"NP", "NOAA NSOF Prime, Suitland MD"},
    {"NB", "NOAA NSOF Backup, Suitland MD"},
    {"XE", "USGS EDDN East, Sioux Falls SD"},
    {"XW", "USGS EDDN West, Sioux Falls SD"},
    {"RE", "USACE MVR East, Rock Island IL"},
    {"RW", "USACE MVR West, Rock Island IL"},
    {"d1", "NIFC West Unit 1, Boise ID"},
    {"d2", "NIFC West Unit 2, Boise ID"},
    {"LE", "USACE LRD East, Cincinnati OH"},
    {"SF", "SFWMD East, West Palm Beach FL"},
    {"OW", "USACE NOW, Omaha NE"},
  };
  for (const auto& s : kSources) {
    if (source == s.code) {
      return s.name;
    }
  }
  return "";
}

std::vector<std::string> Message::armFlags() const {
  static const char* kNames[] = {
    "address corrected", "address uncorrectable", "address invalid",
    "PDT incomplete", "timing error", "unexpected message", "wrong channel",
  };
  std::vector<std::string> out;
  for (int i = 0; i < 7; i++) {
    if (arm & (1 << i)) {
      out.push_back(kNames[i]);
    }
  }
  return out;
}

std::string Message::text() const {
  std::string s;
  s.reserve(data.size());
  for (size_t i = 1; i < data.size(); i++) {
    char c = char(data[i] & 0x7f);
    if (c == '\r' || c == '\n' || c == '\t') {
      s += c;
    } else if (c < 0x20 || c == 0x7f) {
      s += '?';
    } else {
      s += c;
    }
  }
  return s;
}

bool parse(const uint8_t* buf, size_t len, File& out) {
  if (len < kFileHeader + 4) {
    return false;
  }

  out.name = trim(buf, 32);
  out.source = trim(buf + 40, 4);
  out.type = trim(buf + 44, 4);
  if (out.type != "DCSH") {
    return false;
  }
  out.headerCrcOk = le32(buf + 60) == crc32(buf, 60);

  // FILE_SIZE is the ASCII total size, left justified and space filled
  char sz[9];
  memcpy(sz, buf + 32, 8);
  sz[8] = 0;
  out.sizeOk = size_t(strtoul(sz, nullptr, 10)) == len;
  out.fileCrcOk = le32(buf + len - 4) == crc32(buf, len - 4);

  size_t pos = kFileHeader;
  const size_t end = len - 4;
  while (pos + 3 <= end) {
    const uint8_t* b = buf + pos;
    size_t blen = le16(b + 1);
    if (blen < 5 || pos + blen > end) {
      // Damaged length; nothing after this can be trusted
      break;
    }

    Message m;
    m.blockId = b[0];
    m.crcOk = le16(b + blen - 2) == crc16(b, blen - 2);

    if (m.blockId == 1 && blen >= 3 + kDcpHeader + 2) {
      m.sequence = le24(b + 3);
      m.baud = baudFromFlags(b[6]);
      m.cs2 = (b[6] & 0x08) != 0;
      m.parityErrors = (b[6] & 0x10) != 0;
      m.noEot = (b[6] & 0x20) != 0;
      m.arm = b[7];
      m.address = le32(b + 8);
      m.carrierStart = bcdTime(b + 12);
      m.messageEnd = bcdTime(b + 19);
      m.signal = (le16(b + 26) & 0x03ff) / 10.0f;
      int f = le16(b + 28) & 0x3fff;
      if (f & 0x2000) {
        f -= 0x4000;
      }
      m.freqOffset = f / 10.0f;
      uint16_t pn = le16(b + 30);
      m.phaseNoise = (pn & 0x0fff) / 100.0f;
      switch (pn >> 14) {
      case 1: m.modIndex = "normal"; break;
      case 2: m.modIndex = "high"; break;
      case 3: m.modIndex = "low"; break;
      default: m.modIndex = "unknown"; break;
      }
      m.goodPhase = b[32] / 2.0f;
      decodeChannel(b + 33, m);
      m.source = trim(b + 35, 2);
      m.data.assign(b + 3 + kDcpHeader, b + blen - 2);
      out.messages.push_back(std::move(m));
    } else if (m.blockId == 2 && blen >= 3 + kMissedHeader + 2) {
      m.sequence = le24(b + 3);
      m.baud = baudFromFlags(b[6]);
      m.address = le32(b + 7);
      m.carrierStart = bcdTime(b + 11);
      m.messageEnd = bcdTime(b + 18);
      decodeChannel(b + 25, m);
      out.messages.push_back(std::move(m));
    }

    pos += blen;
  }

  return true;
}

} // namespace hrit
} // namespace dcs
