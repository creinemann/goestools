#pragma once

// Parser for the HRIT DCS file format that NOAA has broadcast on
// GOES-R HRIT since 2019 (LRIT file type 130, internal type "DCSH").
//
// Reference: "HRIT DCS File Format", Microcom Design Inc.,
// Revision 1 (2019-01-25) and Revision 2 draft (2026-02).
//
//   FILE   := FILE_HEADER BLOCKS FILE_CRC32
//   BLOCK  := BLK_ID(1) BLK_LNG(2, LE) BLK_HDR BLK_DATA BLK_CRC16(2, LE)
//
// All multi-byte binary fields are little-endian.

#include <cstdint>
#include <string>
#include <vector>

namespace dcs {
namespace hrit {

uint32_t crc32(const uint8_t* buf, size_t len);
uint16_t crc16(const uint8_t* buf, size_t len);

// Times are BCD YYDDDHHMMSSZZZ, stored least significant digit first.
// Returns "YYYY-MM-DDTHH:MM:SS.mmmZ" or "" when the digits are invalid.
std::string bcdTime(const uint8_t* p);

struct Message {
  // 1 = DCP message, 2 = missed message
  int blockId = 0;
  bool crcOk = false;

  uint32_t sequence = 0;
  int baud = 0;              // 100, 300, 1200 (0 = undefined)
  bool cs2 = false;          // certification standard 2 platform
  bool parityErrors = false;
  bool noEot = false;

  // Abnormal received message (ARM) flags
  uint8_t arm = 0;

  uint32_t address = 0;      // corrected platform address
  std::string carrierStart;  // missed message: window start
  std::string messageEnd;    // missed message: window end

  float signal = 0;          // dBm EIRP
  float freqOffset = 0;      // Hz
  float phaseNoise = 0;      // degrees RMS
  float goodPhase = 0;       // percent
  std::string modIndex;      // normal / high / low / unknown
  int channel = 0;
  int spacecraft = 0;        // 1 east, 2 west, 3 central, 4 test
  std::string source;        // two letter DRGS source code

  // Message payload, as received (parity bit still set). The first
  // byte is a message type code rather than platform data.
  std::vector<uint8_t> data;

  int typeId() const { return data.empty() ? -1 : (data[0] & 0x3f); }

  std::string addressHex() const;
  std::string spacecraftName() const;
  std::string sourceName() const;
  std::vector<std::string> armFlags() const;

  // Platform data (after the type code) with the parity bit removed
  // and control characters replaced, suitable for display.
  std::string text() const;
};

struct File {
  std::string name;
  std::string source;
  std::string type;
  bool headerCrcOk = false;
  bool fileCrcOk = false;
  bool sizeOk = false;
  std::vector<Message> messages;
};

// Parse a complete HRIT DCS file (the LRIT data field).
// Returns false if this isn't an HRIT DCS file at all; a file
// with damaged blocks still returns true with what could be read.
bool parse(const uint8_t* buf, size_t len, File& out);

} // namespace hrit
} // namespace dcs
