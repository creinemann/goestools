#include "skip_log.h"

#include <cstdio>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <vector>

#include <nlohmann/json.hpp>

#include "file_writer.h"

namespace {

std::mutex mutex;
std::map<std::string, nlohmann::json> logs;   // full path -> array of entries

std::string iso(time_t t) {
  char buf[32];
  struct tm tm;
  gmtime_r(&t, &tm);
  strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
  return buf;
}

// "./goes19/fd/USRG_GeoColor/{time:%Y-%m-%d}" -> parts without "." or templates
std::vector<std::string> plainParts(const std::string& dir) {
  std::vector<std::string> out;
  std::stringstream ss(dir);
  std::string p;
  while (std::getline(ss, p, '/')) {
    if (p.empty() || p == "." || p.find('{') != std::string::npos) continue;
    out.push_back(p);
  }
  return out;
}

} // namespace

void recordColourSkip(
    FileWriter& fileWriter,
    const std::string& handlerDir,
    const std::string& region,
    const std::string& channelA, time_t timeA,
    const std::string& channelB, time_t timeB) {
  auto parts = plainParts(handlerDir);
  const std::string sat = parts.empty() ? "" : parts.front();
  const std::string product = parts.empty() ? "colour" : parts.back();
  const std::string rel = sat.empty() ? "colour-skips.json" : sat + "/colour-skips.json";
  const std::string path = fileWriter.pathFor(rel);
  const time_t now = time(nullptr);
  const std::string kind = channelA == channelB ? "missing" : "mismatch";

  std::lock_guard<std::mutex> lock(mutex);
  auto& log = logs[path];
  if (!log.is_array()) {
    log = nlohmann::json::array();
    std::ifstream in(path);
    if (in) {
      try { in >> log; } catch (...) { log = nlohmann::json::array(); }
      if (!log.is_array()) log = nlohmann::json::array();
    }
  }

  // keep a week, at most 200 entries
  nlohmann::json kept = nlohmann::json::array();
  for (auto& e : log) {
    if (e.is_object() && e.value("logged", (long long)0) > (long long)now - 7 * 86400) kept.push_back(e);
  }
  log = kept;

  // the same dropped pair seen by another handler: add the product to that entry
  const std::string ta = iso(timeA), tb = iso(timeB);
  bool merged = false;
  for (auto& e : log) {
    if (e.value("region", "") == region && e.value("a_time", "") == ta && e.value("b_time", "") == tb &&
        e.value("a", "") == channelA && e.value("b", "") == channelB) {
      auto& prods = e["products"];
      bool have = false;
      for (auto& p : prods) if (p == product) have = true;
      if (!have) prods.push_back(product);
      merged = true;
      break;
    }
  }
  if (!merged) {
    log.push_back({
      {"logged", (long long)now},
      {"satellite", sat},
      {"region", region},
      {"kind", kind},
      {"a", channelA}, {"a_time", ta},
      {"b", channelB}, {"b_time", tb},
      {"diff_seconds", (long long)(timeB - timeA)},
      {"products", nlohmann::json::array({product})},
    });
    while (log.size() > 200) log.erase(log.begin());
  }

  // write next to it and rename, so a reader never sees half a file
  const std::string tmp = path + ".tmp";
  {
    std::ofstream out(tmp, std::ios::trunc);
    if (!out) return;
    out << log.dump(1) << "\n";
  }
  std::rename(tmp.c_str(), path.c_str());
}
