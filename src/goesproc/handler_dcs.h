#pragma once

#include <map>
#include <set>
#include <string>

#include <nlohmann/json.hpp>

#include "dcs/hrit_dcs.h"

#include "config.h"
#include "file_writer.h"
#include "handler.h"

// Saves GOES HRIT DCS (Data Collection System) messages.
//
// The DCS stream carries tens of thousands of platform reports a day.
// Only the platforms listed in the filter file are saved, as one JSON
// object per line in a daily file:
//
//   <dir>/messages/YYYY-MM-DD.jsonl
//
// Two small summary files are kept up to date for the web pages:
//
//   <dir>/heard.json   every platform heard in the last 48 hours
//   <dir>/status.json  counters (files, messages, CRC errors, filter size)
//
// The filter file holds one platform address (8 hex digits) per line;
// anything after the address or after # is ignored. It is re-read
// whenever it changes, so goesproc does not need a restart.
class DCSHandler : public Handler {
public:
  explicit DCSHandler(
    const Config::Handler& config,
    const std::shared_ptr<FileWriter>& fileWriter);

  virtual ~DCSHandler();

  virtual void handle(std::shared_ptr<const lrit::File> f);

protected:
  struct Heard {
    uint32_t count = 0;
    std::string last;
    float signal = 0;
    int channel = 0;
    int spacecraft = 0;
    int baud = 0;
    time_t seen = 0;
  };

  void loadFilter();
  void loadHeard();
  void saveSummaries(bool force);
  void prune();
  void append(const std::string& day, const std::string& line);

  Config::Handler config_;
  std::shared_ptr<FileWriter> fileWriter_;
  std::string base_;

  std::set<uint32_t> filter_;
  std::string filterPath_;
  time_t filterMtime_ = -1;

  std::map<uint32_t, Heard> heard_;
  time_t lastSave_ = 0;
  time_t lastHeard_ = 0;
  time_t lastPrune_ = 0;

  // Counters since goesproc started
  uint64_t files_ = 0;
  uint64_t messages_ = 0;
  uint64_t missed_ = 0;
  uint64_t kept_ = 0;
  uint64_t crcErrors_ = 0;
  uint64_t fileCrcErrors_ = 0;
  std::string lastFile_;
  time_t started_ = 0;
};
