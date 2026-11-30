// dcsdump: print the contents of GOES HRIT DCS files.
//
// Accepts .lrit files written by goeslrit --dcs (LRIT file type 130)
// or bare .dcs files. Prints one line per message; with --json, one
// JSON object per line instead.

#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <vector>

#include "hrit_dcs.h"
#include "lrit/file.h"

namespace {

std::string esc(const std::string& s) {
  std::string o;
  for (char c : s) {
    if (c == '"' || c == '\\') {
      o += '\\';
      o += c;
    } else if (c == '\n') {
      o += "\\n";
    } else if (c == '\r') {
      o += "\\r";
    } else if (c == '\t') {
      o += "\\t";
    } else {
      o += c;
    }
  }
  return o;
}

bool readData(const std::string& path, std::vector<uint8_t>& out) {
  std::ifstream in(path, std::ifstream::binary);
  std::vector<char> raw((std::istreambuf_iterator<char>(in)),
                        std::istreambuf_iterator<char>());
  if (raw.size() >= 16 && raw[0] == 0) {
    // LRIT file: primary header type 0, use the data field
    auto file = lrit::File(path);
    auto ph = file.getHeader<lrit::PrimaryHeader>();
    if (ph.fileType != 130) {
      return false;
    }
    auto data = file.read();
    out.assign(data.begin(), data.end());
    return true;
  }
  out.assign(raw.begin(), raw.end());
  return true;
}

} // namespace

int main(int argc, char** argv) {
  bool asJson = false;
  bool stats = false;
  std::set<uint32_t> only;
  std::vector<std::string> files;

  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a == "--json") {
      asJson = true;
    } else if (a == "--stats") {
      stats = true;
    } else if (a == "--addr" && i + 1 < argc) {
      only.insert(uint32_t(strtoul(argv[++i], nullptr, 16)));
    } else if (a == "--help" || a == "-h") {
      std::cerr << "Usage: " << argv[0]
                << " [--json] [--stats] [--addr HEX]... FILE..." << std::endl;
      return 0;
    } else {
      files.push_back(a);
    }
  }

  uint64_t nFiles = 0, nMsg = 0, nMissed = 0, nCrc = 0, nFileCrc = 0, nHdrCrc = 0;
  std::set<uint32_t> platforms;

  for (const auto& path : files) {
    std::vector<uint8_t> buf;
    dcs::hrit::File f;
    if (!readData(path, buf) || !dcs::hrit::parse(buf.data(), buf.size(), f)) {
      std::cerr << path << ": not an HRIT DCS file" << std::endl;
      continue;
    }
    nFiles++;
    if (!f.fileCrcOk) nFileCrc++;
    if (!f.headerCrcOk) nHdrCrc++;

    for (const auto& m : f.messages) {
      if (!m.crcOk) nCrc++;
      if (m.blockId == 2) nMissed++; else nMsg++;
      platforms.insert(m.address);
      if (stats || (!only.empty() && only.count(m.address) == 0)) {
        continue;
      }
      if (asJson) {
        std::cout << "{\"file\":\"" << esc(f.name) << "\",\"block\":" << m.blockId
                  << ",\"crc\":" << (m.crcOk ? "true" : "false")
                  << ",\"addr\":\"" << m.addressHex() << "\",\"time\":\"" << m.carrierStart
                  << "\",\"end\":\"" << m.messageEnd << "\",\"sig\":" << m.signal
                  << ",\"freq\":" << m.freqOffset << ",\"ch\":" << m.channel
                  << ",\"sc\":" << m.spacecraft << ",\"baud\":" << m.baud
                  << ",\"seq\":" << m.sequence << ",\"src\":\"" << esc(m.source)
                  << "\",\"type\":" << m.typeId() << ",\"text\":\"" << esc(m.text()) << "\"}" << std::endl;
      } else {
        std::cout << (m.blockId == 2 ? "MISSED " : "") << m.addressHex()
                  << " " << m.carrierStart << " ch" << m.channel
                  << " " << m.spacecraftName() << " " << m.baud << "bd "
                  << m.signal << "dBm " << (m.crcOk ? "" : "CRC-ERR ")
                  << "| " << m.text() << std::endl;
      }
    }
  }

  std::cerr << nFiles << " file(s), " << nMsg << " message(s), " << nMissed
            << " missed, " << platforms.size() << " platform(s); CRC errors: "
            << nCrc << " block, " << nFileCrc << " file, " << nHdrCrc
            << " header" << std::endl;
  return 0;
}
