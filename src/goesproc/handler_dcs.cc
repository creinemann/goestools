#include "handler_dcs.h"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cmath>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iostream>
#include <sstream>

#include <util/fs.h>

using json = nlohmann::json;

namespace {

const time_t kHeardHours = 48;

std::string utcDay(time_t t) {
  struct tm tm;
  gmtime_r(&t, &tm);
  char out[16];
  strftime(out, sizeof(out), "%Y-%m-%d", &tm);
  return out;
}

std::string utcStamp(time_t t) {
  struct tm tm;
  gmtime_r(&t, &tm);
  char out[32];
  strftime(out, sizeof(out), "%Y-%m-%dT%H:%M:%SZ", &tm);
  return out;
}

double r(float v, double scale = 10.0) {
  return std::round(double(v) * scale) / scale;
}

time_t parseStamp(const std::string& s) {
  struct tm tm = {};
  if (strptime(s.c_str(), "%Y-%m-%dT%H:%M:%S", &tm) == nullptr) {
    return 0;
  }
  return timegm(&tm);
}

bool writeAtomic(const std::string& path, const std::string& body) {
  const auto tmp = path + ".tmp";
  {
    std::ofstream out(tmp, std::ofstream::trunc);
    out << body;
    if (!out) {
      return false;
    }
  }
  return rename(tmp.c_str(), path.c_str()) == 0;
}

} // namespace

DCSHandler::DCSHandler(
  const Config::Handler& config,
  const std::shared_ptr<FileWriter>& fileWriter)
  : config_(config),
    fileWriter_(fileWriter) {
  base_ = fileWriter_->pathFor(config_.dir);
  util::mkdirp(base_ + "/messages");

  filterPath_ = config_.dcsFilter;
  if (!filterPath_.empty() && filterPath_[0] != '/') {
    filterPath_ = base_ + "/" + filterPath_;
  }

  started_ = time(nullptr);
  loadFilter();
  loadHeard();
}

DCSHandler::~DCSHandler() {
  if (files_ > 0) {
    saveSummaries(true);
  }
}

void DCSHandler::loadFilter() {
  if (filterPath_.empty()) {
    return;
  }

  struct stat st;
  if (stat(filterPath_.c_str(), &st) != 0) {
    if (filterMtime_ != 0) {
      filter_.clear();
      filterMtime_ = 0;
    }
    return;
  }
  if (st.st_mtime == filterMtime_) {
    return;
  }

  std::set<uint32_t> next;
  std::ifstream in(filterPath_);
  std::string line;
  while (std::getline(in, line)) {
    auto hash = line.find('#');
    if (hash != std::string::npos) {
      line.erase(hash);
    }
    std::istringstream ss(line);
    std::string word;
    if (!(ss >> word) || word.size() != 8) {
      continue;
    }
    char* end = nullptr;
    unsigned long v = strtoul(word.c_str(), &end, 16);
    if (end && *end == '\0') {
      next.insert(uint32_t(v));
    }
  }

  filter_.swap(next);
  filterMtime_ = st.st_mtime;
  std::cout << "DCS: watching " << filter_.size()
            << " platform(s) from " << filterPath_ << std::endl;
}

void DCSHandler::loadHeard() {
  std::ifstream in(base_ + "/heard.json");
  if (!in) {
    return;
  }
  try {
    json j;
    in >> j;
    const time_t cutoff = time(nullptr) - kHeardHours * 3600;
    for (auto it = j["platforms"].begin(); it != j["platforms"].end(); ++it) {
      Heard h;
      h.count = it.value().value("n", 0u);
      h.last = it.value().value("last", "");
      h.signal = it.value().value("sig", 0.0f);
      h.channel = it.value().value("ch", 0);
      h.spacecraft = it.value().value("sc", 0);
      h.baud = it.value().value("baud", 0);
      h.seen = parseStamp(h.last);
      if (h.seen >= cutoff) {
        heard_[uint32_t(strtoul(it.key().c_str(), nullptr, 16))] = h;
      }
    }
  } catch (const std::exception&) {
    // Damaged file; start fresh
  }
}

void DCSHandler::append(const std::string& day, const std::string& line) {
  const auto path = base_ + "/messages/" + day + ".jsonl";
  std::ofstream out(path, std::ofstream::app);
  out << line << '\n';
}

void DCSHandler::saveSummaries(bool force) {
  const time_t now = time(nullptr);
  if (!force && now - lastSave_ < 60) {
    return;
  }
  lastSave_ = now;

  // heard.json grows to a few MB, so only rewrite it every 15 minutes
  // (spares the SD card); status.json is tiny and stays at 1 minute.
  const bool writeHeard = force || now - lastHeard_ >= 15 * 60;

  const time_t cutoff = now - kHeardHours * 3600;
  json platforms = json::object();
  for (auto it = heard_.begin(); it != heard_.end();) {
    if (it->second.seen < cutoff) {
      it = heard_.erase(it);
      continue;
    }
    char key[9];
    snprintf(key, sizeof(key), "%08X", it->first);
    platforms[key] = {
      {"n", it->second.count},
      {"last", it->second.last},
      {"sig", r(it->second.signal)},
      {"ch", it->second.channel},
      {"sc", it->second.spacecraft},
      {"baud", it->second.baud},
    };
    ++it;
  }
  json heard = {
    {"updated", utcStamp(now)},
    {"hours", kHeardHours},
    {"platforms", platforms},
  };
  if (writeHeard) {
    lastHeard_ = now;
    writeAtomic(base_ + "/heard.json", heard.dump());
  }

  json status = {
    {"updated", utcStamp(now)},
    {"started", utcStamp(started_)},
    {"files", files_},
    {"messages", messages_},
    {"missed", missed_},
    {"kept", kept_},
    {"crc_errors", crcErrors_},
    {"file_crc_errors", fileCrcErrors_},
    {"last_file", lastFile_},
    {"filter", filterPath_},
    {"watching", filter_.size()},
    {"all", config_.dcsAll},
    {"heard", heard_.size()},
  };
  writeAtomic(base_ + "/status.json", status.dump(1));
}

void DCSHandler::prune() {
  const time_t now = time(nullptr);
  if (config_.dcsKeepDays <= 0 || now - lastPrune_ < 3600) {
    return;
  }
  lastPrune_ = now;

  const auto oldest = utcDay(now - config_.dcsKeepDays * 86400);
  const auto dir = base_ + "/messages";
  DIR* d = opendir(dir.c_str());
  if (!d) {
    return;
  }
  while (struct dirent* e = readdir(d)) {
    std::string name = e->d_name;
    if (name.size() == 16 && name.compare(10, 6, ".jsonl") == 0 &&
        name.substr(0, 10) < oldest) {
      unlink((dir + "/" + name).c_str());
    }
  }
  closedir(d);
}

void DCSHandler::handle(std::shared_ptr<const lrit::File> f) {
  auto ph = f->getHeader<lrit::PrimaryHeader>();
  if (ph.fileType != 130) {
    return;
  }

  const auto raw = f->read();
  dcs::hrit::File file;
  if (!dcs::hrit::parse(
        reinterpret_cast<const uint8_t*>(raw.data()), raw.size(), file)) {
    // Not the HRIT DCS format (the old LRIT DCS format ended in 2019)
    return;
  }

  loadFilter();
  files_++;
  lastFile_ = file.name;
  if (!file.fileCrcOk) {
    fileCrcErrors_++;
  }

  const time_t now = time(nullptr);
  for (const auto& m : file.messages) {
    if (!m.crcOk) {
      crcErrors_++;
      continue;
    }

    if (m.blockId == 2) {
      missed_++;
    } else {
      messages_++;
      auto& h = heard_[m.address];
      h.count++;
      h.last = m.carrierStart.empty() ? utcStamp(now) : m.carrierStart;
      h.signal = m.signal;
      h.channel = m.channel;
      h.spacecraft = m.spacecraft;
      h.baud = m.baud;
      h.seen = now;
    }

    const bool wanted = config_.dcsAll || filter_.count(m.address) > 0;
    if (!wanted || (m.blockId == 2 && !config_.dcsMissed)) {
      continue;
    }

    json j;
    j["addr"] = m.addressHex();
    j["time"] = m.carrierStart;
    if (m.blockId == 2) {
      j["missed"] = true;
      j["window_end"] = m.messageEnd;
    } else {
      j["end"] = m.messageEnd;
      j["sig"] = r(m.signal);
      j["freq"] = r(m.freqOffset);
      j["phase_noise"] = r(m.phaseNoise, 100.0);
      j["good_phase"] = r(m.goodPhase);
      j["mod"] = m.modIndex;
      j["src"] = m.source;
      j["cs2"] = m.cs2;
      if (m.parityErrors) {
        j["parity_errors"] = true;
      }
      if (m.noEot) {
        j["no_eot"] = true;
      }
      auto arm = m.armFlags();
      if (!arm.empty()) {
        j["arm"] = arm;
      }
      j["type"] = m.typeId();
      j["text"] = m.text();
    }
    j["ch"] = m.channel;
    j["sc"] = m.spacecraftName();
    j["baud"] = m.baud;
    j["seq"] = m.sequence;

    // File by the UTC day the platform transmitted
    std::string day = m.carrierStart.size() >= 10
      ? m.carrierStart.substr(0, 10) : utcDay(now);
    append(day, j.dump());
    kept_++;
  }

  saveSummaries(false);
  prune();
}
