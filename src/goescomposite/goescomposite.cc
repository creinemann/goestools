// goescomposite (USRadioguy addition, Dec 2026)
//
// Stitches full disk images from several geostationary satellites into
// one flat (equirectangular) map, the way Sanchez's "reproject stitch"
// does, but built into goestools and run on the station itself.
//
// Each run reads a recipe (TOML), finds the newest set of matching
// images in the goesproc output folders, and writes one image per
// composite in the recipe:
//
//   <root>/<output>/<name>/<YYYY-MM-DD>/<sat>_COMPOSITE_<name>_<time>.jpg
//   <root>/<output>/<name>/latest.jpg       (web size copy)
//   <root>/<output>/<name>/latest.json      (inputs and times)
//
// Input kinds:
//   color        an already colored image (GeoColor, GeoFusion, ...).
//                Other inputs after the first are color matched to the
//                first where they overlap.
//   gradient     a grey IR / water vapor image. The colors come from the
//                first gradient input's goesproc enhanced image (lut_dir):
//                the tool learns grey level -> color from that pair, so
//                every satellite in the composite gets the same colors.
//                Later inputs are grey matched to the first where they
//                overlap (Himawari's relay uses a different grey scale).
//   ir_geocolor  a grey IR image made to look like GeoColor: Blue Marble
//                (the goesproc GeoColor tint for that satellite) by day,
//                dark blue by night, IR clouds on top. For relayed
//                images that have no visible channel (GOES-18 on a
//                GOES-19 station).
//
// Usage: goescomposite --config FILE [--time YYYY-MM-DDTHH:MM] [--force]
//                      [--only NAME] [--verbose]

#include <getopt.h>
#include <sys/stat.h>
#include <dirent.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iostream>
#include <map>
#include <regex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/opencv.hpp>
#include <toml/toml.h>

using json = nlohmann::json;

namespace {

bool verbose = false;

// ---------------------------------------------------------------- recipe

struct InputCfg {
  std::string satellite;     // goes18, goes19, himawari9 (sets defaults)
  double longitude = NAN;    // sub-satellite longitude used for the image
  double crop = 0;           // empty border per side, fraction of width
  std::string dir;           // folder under root, with <YYYY-MM-DD> subfolders
  std::string pattern;       // optional regex the file name must match
  std::string kind = "color";
  std::string lutDir;        // gradient: matching goesproc enhanced images
  std::string nightIrDir;    // color: Channel 13 (grey) to show clouds on the night side
  bool delines = false;      // remove burned-in map lines
  bool match = true;         // match to the first input in the overlap
  int maxOffset = -1;        // seconds; -1 = composite default
};

struct CompositeCfg {
  std::string name;
  std::string title;
  double lonMin = -180, lonMax = 180;
  double latMin = -81, latMax = 81;
  double res = 0.05;         // degrees per pixel
  int maxOffset = 900;
  bool lines = true;
  std::string nightLights;   // equirectangular city lights (grey); empty = none
  double nightStrength = 1.0;
  std::vector<InputCfg> inputs;
};

struct Recipe {
  std::string root = ".";
  std::string output = "composite";
  std::string share = "/usr/local/share/goestools";
  std::string station;
  int days = 2;
  int backfill = 2;
  int webWidth = 2000;
  int quality = 90;
  std::vector<std::string> maps;
  std::vector<CompositeCfg> composites;
};

// Where each satellite's images sit, as goesproc makes them. Himawari's
// relayed full disk is offset 0.8 degrees and has a small border
// (the same corrections as USRadioguy's Sanchez definitions).
void satelliteDefaults(InputCfg& in) {
  if (!std::isnan(in.longitude)) return;
  if (in.satellite == "goes18") in.longitude = -137.0;
  else if (in.satellite == "goes19") in.longitude = -75.2;
  else if (in.satellite == "goes16") in.longitude = -75.2;
  else if (in.satellite == "himawari9" || in.satellite == "himawari8") {
    in.longitude = 139.9;
    if (in.crop == 0) in.crop = 0.00705;
  } else {
    throw std::runtime_error("input needs a longitude (satellite \"" + in.satellite + "\" unknown)");
  }
}

template <typename T>
T opt(const toml::Value* t, const char* key, T def) {
  auto v = t->find(key);
  return v ? v->as<T>() : def;
}

double optNum(const toml::Value* t, const char* key, double def) {
  auto v = t->find(key);
  if (!v) return def;
  if (v->is<int>()) return v->as<int>();
  return v->as<double>();
}

Recipe loadRecipe(const std::string& file) {
  auto pr = toml::parseFile(file);
  if (!pr.valid()) throw std::runtime_error(file + ": " + pr.errorReason);
  const toml::Value& v = pr.value;
  Recipe r;
  r.root = opt<std::string>(&v, "root", r.root);
  r.output = opt<std::string>(&v, "output", r.output);
  r.share = opt<std::string>(&v, "share", r.share);
  r.station = opt<std::string>(&v, "station", r.station);
  r.days = opt<int>(&v, "days", r.days);
  r.backfill = opt<int>(&v, "backfill", r.backfill);
  r.webWidth = opt<int>(&v, "web_width", r.webWidth);
  r.quality = opt<int>(&v, "quality", r.quality);
  if (auto m = v.find("maps")) r.maps = m->as<std::vector<std::string>>();
  else r.maps = {r.share + "/ne/ne_50m_admin_0_countries_lakes.json"};

  auto cs = v.find("composite");
  if (!cs || cs->size() == 0) throw std::runtime_error(file + ": no [[composite]]");
  for (size_t i = 0; i < cs->size(); i++) {
    auto c = cs->find(i);
    CompositeCfg cc;
    cc.name = c->get<std::string>("name");
    cc.title = opt<std::string>(c, "title", cc.name);
    cc.lonMin = optNum(c, "lon_min", cc.lonMin);
    cc.lonMax = optNum(c, "lon_max", cc.lonMax);
    cc.latMin = optNum(c, "lat_min", cc.latMin);
    cc.latMax = optNum(c, "lat_max", cc.latMax);
    cc.res = optNum(c, "resolution", cc.res);
    cc.maxOffset = opt<int>(c, "max_offset", cc.maxOffset);
    cc.lines = opt<bool>(c, "map_lines", cc.lines);
    cc.nightLights = opt<std::string>(c, "night_lights", "");
    cc.nightStrength = optNum(c, "night_strength", cc.nightStrength);
    if (cc.lonMax <= cc.lonMin) cc.lonMax += 360;
    auto ins = c->find("input");
    if (!ins || ins->size() == 0) throw std::runtime_error(cc.name + ": no [[composite.input]]");
    for (size_t j = 0; j < ins->size(); j++) {
      auto t = ins->find(j);
      InputCfg in;
      in.satellite = opt<std::string>(t, "satellite", "");
      in.longitude = optNum(t, "longitude", NAN);
      in.crop = optNum(t, "crop", 0);
      in.dir = t->get<std::string>("dir");
      in.pattern = opt<std::string>(t, "pattern", "");
      in.kind = opt<std::string>(t, "kind", in.kind);
      in.lutDir = opt<std::string>(t, "lut_dir", "");
      in.nightIrDir = opt<std::string>(t, "night_ir_dir", "");
      in.delines = opt<bool>(t, "delines", in.delines);
      in.match = opt<bool>(t, "match", in.match);
      in.maxOffset = opt<int>(t, "max_offset", -1);
      if (in.kind != "color" && in.kind != "gradient" && in.kind != "ir_geocolor")
        throw std::runtime_error(cc.name + ": unknown kind \"" + in.kind + "\"");
      satelliteDefaults(in);
      cc.inputs.push_back(in);
    }
    r.composites.push_back(cc);
  }
  return r;
}

// ---------------------------------------------------------------- files

struct Found {
  std::string path;
  time_t t;
};

bool parseStamp(const std::string& name, time_t& t) {
  static const std::regex re("(\\d{8})T(\\d{6})Z");
  std::smatch m;
  if (!std::regex_search(name, m, re)) return false;
  struct tm tm = {};
  if (!strptime((m[1].str() + m[2].str()).c_str(), "%Y%m%d%H%M%S", &tm)) return false;
  t = timegm(&tm);
  return true;
}

std::vector<std::string> listDir(const std::string& dir) {
  std::vector<std::string> out;
  DIR* d = opendir(dir.c_str());
  if (!d) return out;
  while (auto e = readdir(d)) {
    if (e->d_name[0] == '.') continue;
    out.push_back(e->d_name);
  }
  closedir(d);
  std::sort(out.begin(), out.end());
  return out;
}

bool exists(const std::string& p) {
  struct stat st;
  return stat(p.c_str(), &st) == 0;
}

void mkdirs(const std::string& p) {
  std::string cur;
  for (size_t i = 0; i < p.size(); i++) {
    cur += p[i];
    if (p[i] == '/' && cur.size() > 1) mkdir(cur.c_str(), 0755);
  }
  mkdir(p.c_str(), 0755);
}

// Newest first. Files changed in the last 20 s may still be being written.
std::vector<Found> findImages(const Recipe& r, const std::string& dir,
                              const std::string& pattern, int days) {
  std::vector<Found> out;
  std::string base = r.root + "/" + dir;
  auto sub = listDir(base);
  std::regex pre(pattern.empty() ? ".*" : pattern);
  time_t now = time(nullptr);
  int taken = 0;
  for (auto it = sub.rbegin(); it != sub.rend() && taken < days; ++it) {
    if (!std::regex_match(*it, std::regex("\\d{4}-\\d{2}-\\d{2}"))) continue;
    taken++;
    for (auto& f : listDir(base + "/" + *it)) {
      if (!std::regex_search(f, std::regex("\\.(jpg|jpeg|png)$", std::regex::icase))) continue;
      if (!std::regex_search(f, pre)) continue;
      time_t t;
      if (!parseStamp(f, t)) continue;
      std::string p = base + "/" + *it + "/" + f;
      struct stat st;
      if (stat(p.c_str(), &st) != 0) continue;
      if (now >= st.st_mtime && now - st.st_mtime < 20) continue;   // still being written
      out.push_back({p, t});
    }
  }
  std::sort(out.begin(), out.end(), [](const Found& a, const Found& b) { return a.t > b.t; });
  return out;
}

const Found* nearest(const std::vector<Found>& v, time_t t, int maxOffset) {
  const Found* best = nullptr;
  for (auto& f : v) {
    long d = std::labs((long)(f.t - t));
    if (d <= maxOffset && (!best || d < std::labs((long)(best->t - t)))) best = &f;
  }
  return best;
}

std::string stamp(time_t t, const char* fmt) {
  char buf[64];
  struct tm tm;
  gmtime_r(&t, &tm);
  strftime(buf, sizeof(buf), fmt, &tm);
  return buf;
}

// ---------------------------------------------------------------- geometry

const double REQ = 6378137.0, RPOL = 6356752.31414, HSAT = 42164160.0;
const double DISK = 0.303688;   // scan angle across the full disk (rad)

struct Grid {
  double lonMin, latMax, res;
  int w, h;
  double lon(int x) const { return lonMin + (x + 0.5) * res; }
  double lat(int y) const { return latMax - (y + 0.5) * res; }
};

// Scan-angle lookup for rows [y0, y0+rows) of the grid: map_x, map_y
// (source pixels, for cv::remap) and blend weight (0 = not seen).
// Weight falls off with the angle from the sub-satellite point, so the
// satellite with the straighter view wins and the seam is feathered.
void lookup(const Grid& g, int y0, int rows, double satLon, int n, double crop,
            cv::Mat& mx, cv::Mat& my, cv::Mat& w) {
  mx.create(rows, g.w, CV_32F);
  my.create(rows, g.w, CV_32F);
  w.create(rows, g.w, CV_32F);
  const double ifov = DISK / (n * (1 - 2 * crop));
  const double e2 = 1 - (RPOL / REQ) * (RPOL / REQ);
  std::vector<double> cl(g.w), sl(g.w);
  for (int x = 0; x < g.w; x++) {
    double lam = (g.lon(x) - satLon) * M_PI / 180;
    cl[x] = cos(lam);
    sl[x] = sin(lam);
  }
  for (int r = 0; r < rows; r++) {
    double phi = g.lat(y0 + r) * M_PI / 180;
    double phic = atan((RPOL / REQ) * (RPOL / REQ) * tan(phi));
    double cp = cos(phic), sp = sin(phic);
    double rc = RPOL / sqrt(1 - e2 * cp * cp);
    double cphi = cos(phi);
    float* px = mx.ptr<float>(r);
    float* py = my.ptr<float>(r);
    float* pw = w.ptr<float>(r);
    for (int x = 0; x < g.w; x++) {
      double sx = HSAT - rc * cp * cl[x];
      double sy = -rc * cp * sl[x];
      double sz = rc * sp;
      bool hidden = HSAT * (HSAT - sx) < sy * sy + (REQ / RPOL) * (REQ / RPOL) * sz * sz;
      double cosc = cphi * cl[x];
      double wt = (cosc - 0.22) / 0.78;
      if (hidden || wt <= 0) {
        px[x] = py[x] = -10;
        pw[x] = 0;
        continue;
      }
      wt = std::min(1.0, wt);
      double xs = asin(-sy / sqrt(sx * sx + sy * sy + sz * sz));
      double ys = atan(sz / sx);
      px[x] = (float)(n / 2.0 + xs / ifov - 0.5);
      py[x] = (float)(n / 2.0 - ys / ifov - 0.5);
      pw[x] = (float)(wt * wt * wt);
    }
  }
}

// Cosine of the sun's zenith angle (NOAA approximation, good to ~0.5 deg).
struct Sun {
  double decl, eqt;
  explicit Sun(time_t t) {
    struct tm tm;
    gmtime_r(&t, &tm);
    double hours = tm.tm_hour + tm.tm_min / 60.0;
    double gam = 2 * M_PI / 365 * (tm.tm_yday + (hours - 12) / 24);
    decl = 0.006918 - 0.399912 * cos(gam) + 0.070257 * sin(gam) - 0.006758 * cos(2 * gam) +
           0.000907 * sin(2 * gam) - 0.002697 * cos(3 * gam) + 0.00148 * sin(3 * gam);
    eqt = 229.18 * (0.000075 + 0.001868 * cos(gam) - 0.032077 * sin(gam) -
                    0.014615 * cos(2 * gam) - 0.040849 * sin(2 * gam));
    minutes = tm.tm_hour * 60 + tm.tm_min + tm.tm_sec / 60.0;
  }
  double minutes;
  double cosz(double lat, double lon) const {
    double ha = ((minutes + eqt + 4 * lon) / 4 - 180) * M_PI / 180;
    double p = lat * M_PI / 180;
    return sin(p) * sin(decl) + cos(p) * cos(decl) * cos(ha);
  }
};

// ---------------------------------------------------------------- images

// Remove thin bright burned-in map lines (relayed images carry them).
void delines(cv::Mat& img) {
  cv::Mat g;
  if (img.channels() == 3) cv::cvtColor(img, g, cv::COLOR_BGR2GRAY);
  else g = img;
  cv::Mat th;
  cv::morphologyEx(g, th, cv::MORPH_TOPHAT, cv::Mat::ones(5, 5, CV_8U));
  cv::Mat mask = (th > 35) & (g > 60);
  cv::dilate(mask, mask, cv::Mat::ones(2, 2, CV_8U));
  cv::Mat med;
  cv::medianBlur(img, med, 7);
  med.copyTo(img, mask);
}

// 256-entry quantile mapping that makes src's levels look like ref's.
// Levels outside what the overlap saw are shifted along with the
// nearest seen level, and never land on 0 (0 means "no data").
std::vector<uint8_t> quantileMap(const std::vector<double>& hs, const std::vector<double>& hr) {
  std::vector<double> cs(256), cr(256);
  double ss = 0, sr = 0;
  for (int i = 0; i < 256; i++) { ss += hs[i]; sr += hr[i]; cs[i] = ss; cr[i] = sr; }
  int sLo = 0, sHi = 255;
  while (sLo < 255 && hs[sLo] == 0) sLo++;
  while (sHi > 0 && hs[sHi] == 0) sHi--;
  std::vector<int> m(256);
  int j = 0;
  for (int i = sLo; i <= sHi; i++) {
    double q = cs[i] / std::max(ss, 1.0);
    while (j < 255 && cr[j] / std::max(sr, 1.0) < q) j++;
    m[i] = j;
  }
  for (int i = 0; i < sLo; i++) m[i] = m[sLo] - (sLo - i);
  for (int i = sHi + 1; i < 256; i++) m[i] = m[sHi] + (i - sHi);
  std::vector<uint8_t> out(256);
  for (int i = 0; i < 256; i++) out[i] = (uint8_t)std::min(255, std::max(i == 0 ? 0 : 1, m[i]));
  return out;
}

// Learn grey level -> color from a grey image and its goesproc enhanced
// version (same scan). Median per level; gaps filled from neighbours.
bool learnGradient(const cv::Mat& grey, const cv::Mat& enh, cv::Mat& lut) {
  if (grey.size() != enh.size()) return false;
  std::vector<std::vector<uint8_t>> ch[3];
  for (int c = 0; c < 3; c++) ch[c].resize(256);
  for (int y = 0; y < grey.rows; y += 3) {
    const uint8_t* g = grey.ptr<uint8_t>(y);
    const cv::Vec3b* e = enh.ptr<cv::Vec3b>(y);
    for (int x = 0; x < grey.cols; x += 3) {
      if (ch[0][g[x]].size() > 4000) continue;
      for (int c = 0; c < 3; c++) ch[c][g[x]].push_back(e[x][c]);
    }
  }
  lut.create(1, 256, CV_8UC3);
  std::vector<int> known;
  for (int i = 0; i < 256; i++) {
    if (ch[0][i].size() < 25) continue;
    for (int c = 0; c < 3; c++) {
      auto& v = ch[c][i];
      std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
      lut.at<cv::Vec3b>(0, i)[c] = v[v.size() / 2];
    }
    known.push_back(i);
  }
  if (known.size() < 20) return false;
  for (int i = 0; i < 256; i++) {
    auto hi = std::lower_bound(known.begin(), known.end(), i);
    if (hi != known.end() && *hi == i) continue;
    int a = hi == known.begin() ? *hi : *(hi - 1);
    int b = hi == known.end() ? known.back() : *hi;
    float t = (b == a) ? 0 : float(i - a) / (b - a);
    for (int c = 0; c < 3; c++)
      lut.at<cv::Vec3b>(0, i)[c] = cv::saturate_cast<uint8_t>(
        lut.at<cv::Vec3b>(0, a)[c] * (1 - t) + lut.at<cv::Vec3b>(0, b)[c] * t);
  }
  lut.at<cv::Vec3b>(0, 0) = cv::Vec3b(0, 0, 0);   // outside the disk
  return true;
}

struct Source {
  InputCfg cfg;
  Found file;
  cv::Mat img;               // CV_8U (grey kinds) or CV_8UC3 (color)
  cv::Mat tint;              // ir_geocolor: Blue Marble in this view
  cv::Mat nightIr;           // color: grey IR for night-side clouds
  cv::Mat match;             // 1x256 CV_8U or CV_8UC3 (identity if unset)
  int n = 0;
};

cv::Mat identity(int channels) {
  cv::Mat m(1, 256, channels == 3 ? CV_8UC3 : CV_8U);
  for (int i = 0; i < 256; i++) {
    if (channels == 3) m.at<cv::Vec3b>(0, i) = cv::Vec3b(i, i, i);
    else m.at<uint8_t>(0, i) = i;
  }
  return m;
}

cv::Mat loadTint(const Recipe& r, const std::string& sat, time_t t) {
  struct tm tm;
  gmtime_r(&t, &tm);
  // Blend the two nearest months like goesproc's GeoColor does.
  int m0 = tm.tm_mon + 1, m1;
  float f;
  if (tm.tm_mday >= 15) { m1 = m0 % 12 + 1; f = (tm.tm_mday - 15) / 30.0f; }
  else { m1 = m0; m0 = (m0 + 10) % 12 + 1; f = 0.5f + tm.tm_mday / 30.0f; }
  char a[32], b[32];
  snprintf(a, sizeof(a), "_tint_%02d.jpg", m0);
  snprintf(b, sizeof(b), "_tint_%02d.jpg", m1);
  std::string base = r.share + "/usradioguy/geocolor/" + (sat == "goes16" ? "goes19" : sat);
  cv::Mat t0 = cv::imread(base + a), t1 = cv::imread(base + b);
  if (t0.empty() || t1.empty() || t0.size() != t1.size()) return cv::Mat();
  cv::Mat out;
  cv::addWeighted(t0, 1 - f, t1, f, 0, out);
  return out;
}

// ---------------------------------------------------------------- compose

struct Result {
  cv::Mat img;
  cv::Mat cover;   // CV_8U, 255 where any satellite sees the ground
};

// Sample every input on a coarse grid to match grey levels / colors of
// later inputs to the first one where they overlap.
void matchInputs(const Grid& fine, std::vector<Source>& src) {
  Grid g = fine;
  g.res = 0.2;
  g.w = (int)std::ceil(fine.w * fine.res / g.res);
  g.h = (int)std::ceil(fine.h * fine.res / g.res);
  std::vector<cv::Mat> px(src.size()), wt(src.size());
  for (size_t i = 0; i < src.size(); i++) {
    cv::Mat mx, my;
    lookup(g, 0, g.h, src[i].cfg.longitude, src[i].n, src[i].cfg.crop, mx, my, wt[i]);
    cv::remap(src[i].img, px[i], mx, my, cv::INTER_LINEAR, cv::BORDER_CONSTANT);
  }
  for (size_t i = 1; i < src.size(); i++) {
    Source& s = src[i];
    if (!s.cfg.match || s.cfg.kind == "ir_geocolor") continue;
    // reference: the first input of the same kind
    size_t ref = 0;
    while (ref < i && src[ref].cfg.kind != s.cfg.kind) ref++;
    if (ref == i) continue;
    int ch = s.img.channels();
    std::vector<std::vector<double>> hs(ch, std::vector<double>(256, 0)), hr(hs);
    long count = 0;
    for (int y = 0; y < g.h; y++) {
      const float* a = wt[ref].ptr<float>(y);
      const float* b = wt[i].ptr<float>(y);
      for (int x = 0; x < g.w; x++) {
        if (a[x] < 0.02 || b[x] < 0.02) continue;
        if (ch == 3) {
          cv::Vec3b va = px[ref].at<cv::Vec3b>(y, x), vb = px[i].at<cv::Vec3b>(y, x);
          if (va == cv::Vec3b(0, 0, 0) || vb == cv::Vec3b(0, 0, 0)) continue;
          for (int c = 0; c < 3; c++) { hr[c][va[c]]++; hs[c][vb[c]]++; }
        } else {
          uint8_t va = px[ref].at<uint8_t>(y, x), vb = px[i].at<uint8_t>(y, x);
          if (va == 0 || vb == 0) continue;
          hr[0][va]++; hs[0][vb]++;
        }
        count++;
      }
    }
    if (count < 1500) {
      if (verbose) std::cerr << "  " << s.cfg.satellite << ": overlap too small to match (" << count << ")\n";
      continue;
    }
    s.match = identity(ch);
    for (int c = 0; c < ch; c++) {
      std::vector<uint8_t> m;
      if (ch == 1) {
        // grey: full quantile matching (different calibrations)
        m = quantileMap(hs[c], hr[c]);
      } else {
        // color: gentle brightness/contrast per channel, so land and
        // ocean keep their hue while the overall look matches
        auto stats = [](const std::vector<double>& h, double& mean, double& sd) {
          double n = 0, s1 = 0, s2 = 0;
          for (int v = 0; v < 256; v++) { n += h[v]; s1 += h[v] * v; s2 += h[v] * v * v; }
          mean = s1 / std::max(n, 1.0);
          sd = std::sqrt(std::max(1.0, s2 / std::max(n, 1.0) - mean * mean));
        };
        double ms, ss, mr, sr;
        stats(hs[c], ms, ss);
        stats(hr[c], mr, sr);
        double gain = std::min(1.5, std::max(0.7, sr / ss));
        m.resize(256);
        for (int v = 0; v < 256; v++)
          m[v] = (uint8_t)std::min(255.0, std::max(v == 0 ? 0.0 : 1.0, (v - ms) * gain + mr));
      }
      for (int v = 0; v < 256; v++) {
        if (ch == 3) s.match.at<cv::Vec3b>(0, v)[c] = m[v];
        else s.match.at<uint8_t>(0, v) = m[v];
      }
    }
    if (ch == 1) s.match.at<uint8_t>(0, 0) = 0;
    if (verbose) std::cerr << "  " << s.cfg.satellite << ": matched to " << src[ref].cfg.satellite
                           << " over " << count << " samples\n";
  }
}

// IR clouds as GeoColor shows them: opacity and brightness from the
// goesproc Channel 13 grey (clear ocean ~0.2, cloud 0.27..0.6).
inline void irCloud(float v, float day, float& a, cv::Vec3f& cloud) {
  a = std::pow(std::min(1.0f, std::max(0.0f, (v - 0.22f) / 0.22f)), 1.1f);
  float cl = std::min(1.0f, std::max(0.0f, 0.55f + (v - 0.22f) * 2.0f)) * 255 * (0.6f + 0.4f * day);
  cloud = cv::Vec3f(cl + 30 * (1 - day), cl + 10 * (1 - day), cl);
}

// City lights on the night side where the sky is clear: the lights map
// (equirectangular, grey) is added in warm colors, fading in through
// twilight and hidden under bright (cloudy) pixels.
void addLights(const Grid& g, int y0, cv::Mat& out, const cv::Mat& lights, double strength, const Sun& sun) {
  const double W = lights.cols, H = lights.rows;
  for (int r = 0; r < out.rows; r++) {
    double lat = g.lat(y0 + r);
    int ly = std::min(lights.rows - 1, std::max(0, (int)((90 - lat) / 180 * H)));
    const uint8_t* lp = lights.ptr<uint8_t>(ly);
    cv::Vec3f* o = out.ptr<cv::Vec3f>(r);
    for (int x = 0; x < out.cols; x++) {
      double lon = g.lon(x);
      int lx = (int)(std::fmod(lon + 540, 360) / 360 * W);
      if (lx >= lights.cols) lx = lights.cols - 1;
      float L = lp[lx] / 255.0f;
      if (L < 0.03f) continue;
      float night = (float)std::min(1.0, std::max(0.0, (0.05 - sun.cosz(lat, lon)) / 0.15));
      if (night <= 0) continue;
      float Y = 0.114f * o[x][0] + 0.587f * o[x][1] + 0.299f * o[x][2];
      float clear = std::min(1.0f, std::max(0.0f, (110 - Y) / 70));
      float a = (float)strength * night * clear * std::pow(L, 0.8f) * 255;
      o[x][0] += a * 0.45f;
      o[x][1] += a * 0.80f;
      o[x][2] += a * 1.00f;
    }
  }
}

Result compose(const Grid& g, std::vector<Source>& src, const cv::Mat& gradLut, time_t when,
               const cv::Mat& lights = cv::Mat(), double lightStrength = 1.0) {
  Result res;
  res.img = cv::Mat::zeros(g.h, g.w, CV_8UC3);
  res.cover = cv::Mat::zeros(g.h, g.w, CV_8U);
  Sun sun(when);
  const int strip = 128;
  for (int y0 = 0; y0 < g.h; y0 += strip) {
    int rows = std::min(strip, g.h - y0);
    cv::Mat acc = cv::Mat::zeros(rows, g.w, CV_32FC3);
    cv::Mat wsum = cv::Mat::zeros(rows, g.w, CV_32F);
    for (auto& s : src) {
      cv::Mat mx, my, w, px;
      lookup(g, y0, rows, s.cfg.longitude, s.n, s.cfg.crop, mx, my, w);
      cv::remap(s.img, px, mx, my, cv::INTER_LINEAR, cv::BORDER_CONSTANT);
      // Pixels the satellite cannot use (black space) carry no weight.
      cv::Mat valid;
      {
        cv::Mat grey1 = px;
        if (px.channels() == 3) cv::cvtColor(px, grey1, cv::COLOR_BGR2GRAY);
        valid = grey1 > 0;
      }
      if (!s.match.empty()) cv::LUT(px, s.match, px);
      cv::Mat col;
      if (s.cfg.kind == "color") {
        col = px;
        if (!s.nightIr.empty()) {
          // GeoColor is nearly black at night: put the IR clouds in
          float k = float(s.nightIr.cols) / s.n;
          cv::Mat tx = (mx + 0.5f) * k - 0.5f, ty = (my + 0.5f) * k - 0.5f, irp;
          cv::remap(s.nightIr, irp, tx, ty, cv::INTER_LINEAR, cv::BORDER_CONSTANT);
          col = px.clone();
          for (int r = 0; r < rows; r++) {
            const uint8_t* ir = irp.ptr<uint8_t>(r);
            cv::Vec3b* o = col.ptr<cv::Vec3b>(r);
            double lat = g.lat(y0 + r);
            for (int x = 0; x < g.w; x++) {
              if (!ir[x]) continue;
              float day = (float)std::min(1.0, std::max(0.0, (sun.cosz(lat, g.lon(x)) + 0.05) / 0.2));
              if (day >= 1) continue;
              float a;
              cv::Vec3f cloud;
              irCloud(ir[x] / 255.0f, day, a, cloud);
              a *= 1 - day;
              cv::Vec3f c = cv::Vec3f(o[x]) * (1 - a) + cloud * a;
              // keep whichever is brighter, so GeoColor's own night clouds stay
              for (int k2 = 0; k2 < 3; k2++) o[x][k2] = cv::saturate_cast<uint8_t>(std::max((float)o[x][k2], c[k2]));
            }
          }
        }
      } else if (s.cfg.kind == "gradient") {
        cv::Mat g3;
        cv::cvtColor(px, g3, cv::COLOR_GRAY2BGR);
        if (!gradLut.empty()) cv::LUT(g3, gradLut, col);
        else col = g3;
      } else {   // ir_geocolor
        cv::Mat tint;
        if (!s.tint.empty()) {
          float k = float(s.tint.cols) / s.n;
          cv::Mat tx = (mx + 0.5f) * k - 0.5f, ty = (my + 0.5f) * k - 0.5f;
          cv::remap(s.tint, tint, tx, ty, cv::INTER_LINEAR, cv::BORDER_CONSTANT);
        }
        col.create(rows, g.w, CV_8UC3);
        for (int r = 0; r < rows; r++) {
          const uint8_t* ir = px.ptr<uint8_t>(r);
          const float* pw = w.ptr<float>(r);
          cv::Vec3b* o = col.ptr<cv::Vec3b>(r);
          const cv::Vec3b* tp = tint.empty() ? nullptr : tint.ptr<cv::Vec3b>(r);
          double lat = g.lat(y0 + r);
          for (int x = 0; x < g.w; x++) {
            if (pw[x] <= 0) { o[x] = cv::Vec3b(0, 0, 0); continue; }
            float day = (float)std::min(1.0, std::max(0.0, (sun.cosz(lat, g.lon(x)) + 0.05) / 0.2));
            cv::Vec3f base = tp ? cv::Vec3f(tp[x]) : cv::Vec3f(60, 40, 20);
            cv::Vec3f night = base * 0.06f + cv::Vec3f(6, 3, 1);   // near black, like GeoColor at night
            cv::Vec3f ground = base * day + night * (1 - day);
            float a;
            cv::Vec3f cloud;
            irCloud(ir[x] / 255.0f, day, a, cloud);
            cv::Vec3f c = ground * (1 - a) + cloud * a;
            o[x] = cv::Vec3b(cv::saturate_cast<uint8_t>(c[0]), cv::saturate_cast<uint8_t>(c[1]),
                             cv::saturate_cast<uint8_t>(c[2]));
          }
        }
      }
      cv::Mat wv;
      w.copyTo(wv);
      wv.setTo(0, ~valid);
      cv::Mat colf, w3;
      col.convertTo(colf, CV_32FC3);
      cv::Mat ch[] = {wv, wv, wv};
      cv::merge(ch, 3, w3);
      acc += colf.mul(w3);
      wsum += wv;
    }
    cv::Mat ws3, out;
    cv::Mat wsafe = cv::max(wsum, 1e-6);
    cv::Mat ch[] = {wsafe, wsafe, wsafe};
    cv::merge(ch, 3, ws3);
    cv::divide(acc, ws3, out);
    if (!lights.empty()) addLights(g, y0, out, lights, lightStrength, sun);
    out.convertTo(res.img.rowRange(y0, y0 + rows), CV_8UC3);
    cv::Mat cov = wsum > 0.002;
    cov.copyTo(res.cover.rowRange(y0, y0 + rows));
  }
  res.img.setTo(0, ~res.cover);
  return res;
}

void drawLines(const Recipe& r, const Grid& g, Result& res) {
  cv::Mat layer = cv::Mat::zeros(res.img.size(), CV_8U);
  const int shift = 2;
  for (auto& path : r.maps) {
    std::ifstream f(path);
    if (!f.good()) { std::cerr << "map file missing: " << path << "\n"; continue; }
    json j;
    f >> j;
    auto ring = [&](const json& coords) {
      std::vector<cv::Point> seg;
      double px = 0;
      auto flush = [&]() {
        if (seg.size() > 1) cv::polylines(layer, std::vector<std::vector<cv::Point>>{seg}, false, 255, 1, cv::LINE_AA, shift);
        seg.clear();
      };
      for (auto& p : coords) {
        double lon = p[0].get<double>(), lat = p[1].get<double>();
        double x = std::fmod(lon - g.lonMin + 720, 360) / g.res;
        double y = (g.latMax - lat) / g.res;
        if (!seg.empty() && std::fabs(x - px) > 180 / g.res) flush();
        seg.emplace_back((int)std::lround(x * (1 << shift)), (int)std::lround(y * (1 << shift)));
        px = x;
      }
      flush();
    };
    for (auto& feat : j["features"]) {
      auto& geom = feat["geometry"];
      if (geom.is_null()) continue;
      std::string type = geom["type"];
      if (type == "Polygon") for (auto& rg : geom["coordinates"]) ring(rg);
      else if (type == "MultiPolygon") for (auto& pl : geom["coordinates"]) for (auto& rg : pl) ring(rg);
      else if (type == "LineString") ring(geom["coordinates"]);
      else if (type == "MultiLineString") for (auto& rg : geom["coordinates"]) ring(rg);
    }
  }
  // light grey lines at 60%, only where there is imagery
  for (int y = 0; y < layer.rows; y++) {
    const uint8_t* l = layer.ptr<uint8_t>(y);
    const uint8_t* c = res.cover.ptr<uint8_t>(y);
    cv::Vec3b* o = res.img.ptr<cv::Vec3b>(y);
    for (int x = 0; x < layer.cols; x++) {
      if (!l[x] || !c[x]) continue;
      float a = 0.6f * l[x] / 255;
      for (int k = 0; k < 3; k++) o[x][k] = cv::saturate_cast<uint8_t>(o[x][k] * (1 - a) + 205 * a);
    }
  }
}

void label(cv::Mat& img, const std::string& text) {
  int font = cv::FONT_HERSHEY_SIMPLEX;
  double scale = std::max(0.5, img.cols / 2400.0);
  int th = std::max(1, (int)std::lround(scale * 1.6));
  int base = 0;
  cv::Size sz = cv::getTextSize(text, font, scale, th, &base);
  int pad = (int)(sz.height * 0.6);
  cv::Rect bar(0, img.rows - sz.height - base - 2 * pad, std::min(img.cols, sz.width + 2 * pad),
               sz.height + base + 2 * pad);
  cv::Mat roi = img(bar);
  roi *= 0.35;
  cv::putText(img, text, cv::Point(pad, img.rows - pad - base), font, scale, cv::Scalar(235, 235, 235), th, cv::LINE_AA);
}

std::string satName(const std::string& s) {
  if (s == "goes18") return "GOES-18";
  if (s == "goes19") return "GOES-19";
  if (s == "goes16") return "GOES-16";
  if (s == "himawari9") return "Himawari-9";
  if (s == "himawari8") return "Himawari-8";
  return s;
}

bool writeJpeg(const std::string& path, const cv::Mat& img, int quality) {
  std::string tmp = path + ".tmp.jpg";
  if (!cv::imwrite(tmp, img, {cv::IMWRITE_JPEG_QUALITY, quality})) return false;
  return rename(tmp.c_str(), path.c_str()) == 0;
}

// Make one composite for primary time t. Returns false if skipped.
bool makeOne(const Recipe& r, const CompositeCfg& c, const Found& primary,
             const std::vector<std::vector<Found>>& lists, bool force) {
  std::string first = c.inputs[0].satellite;
  std::string day = stamp(primary.t, "%Y-%m-%d");
  std::string outDir = r.root + "/" + r.output + "/" + c.name + "/" + day;
  std::string outFile = outDir + "/" + first + "_COMPOSITE_" + c.name + "_" +
                        stamp(primary.t, "%Y%m%dT%H%M%SZ") + ".jpg";
  if (!force && exists(outFile)) return false;

  // Find every partner image first (cheap), then load.
  std::vector<const Found*> files;
  for (size_t i = 0; i < c.inputs.size(); i++) {
    const InputCfg& in = c.inputs[i];
    int maxOff = in.maxOffset >= 0 ? in.maxOffset : c.maxOffset;
    const Found* f = i == 0 ? &primary : nearest(lists[i], primary.t, maxOff);
    if (!f) {
      if (verbose) std::cerr << c.name << " " << stamp(primary.t, "%H:%M") << ": no "
                             << satName(in.satellite) << " image within " << maxOff / 60 << " min\n";
      return false;
    }
    files.push_back(f);
  }

  std::vector<Source> src;
  for (size_t i = 0; i < c.inputs.size(); i++) {
    const InputCfg& in = c.inputs[i];
    const Found* f = files[i];
    Source s;
    s.cfg = in;
    s.file = *f;
    bool grey = in.kind != "color";
    s.img = cv::imread(f->path, grey ? cv::IMREAD_GRAYSCALE : cv::IMREAD_COLOR);
    if (s.img.empty()) { std::cerr << "cannot read " << f->path << "\n"; return false; }
    if (s.img.cols != s.img.rows) { std::cerr << "not a full disk: " << f->path << "\n"; return false; }
    s.n = s.img.cols;
    if (in.delines) delines(s.img);
    if (in.kind == "color" && !in.nightIrDir.empty()) {
      auto irs = findImages(r, in.nightIrDir, "", r.days);
      const Found* irf = nearest(irs, f->t, 300);
      if (irf) {
        s.nightIr = cv::imread(irf->path, cv::IMREAD_GRAYSCALE);
        if (!s.nightIr.empty()) delines(s.nightIr);
      } else if (verbose) {
        std::cerr << "  " << satName(in.satellite) << ": no Channel 13 image for night clouds\n";
      }
    }
    if (in.kind == "ir_geocolor") {
      s.tint = loadTint(r, in.satellite, primary.t);
      if (s.tint.empty()) std::cerr << "no GeoColor tint for " << in.satellite << " in " << r.share << "\n";
    }
    src.push_back(std::move(s));
  }

  // Gradient colors: learn from the first gradient input and its
  // goesproc enhanced image; keep a copy to use when the pair is missing.
  cv::Mat gradLut;
  for (auto& s : src) {
    if (s.cfg.kind != "gradient" || s.cfg.lutDir.empty()) continue;
    std::string lutFile = r.root + "/" + r.output + "/" + c.name + "/colors.png";
    auto enh = findImages(r, s.cfg.lutDir, "", r.days + 1);
    const Found* e = nearest(enh, s.file.t, 0);
    if (e) {
      cv::Mat ei = cv::imread(e->path, cv::IMREAD_COLOR);
      cv::Mat gi = cv::imread(s.file.path, cv::IMREAD_GRAYSCALE);
      if (learnGradient(gi, ei, gradLut)) {
        mkdirs(r.root + "/" + r.output + "/" + c.name);
        cv::imwrite(lutFile, gradLut);
      }
    }
    if (gradLut.empty()) gradLut = cv::imread(lutFile, cv::IMREAD_COLOR);
    if (gradLut.empty()) std::cerr << c.name << ": no enhanced image to take colors from yet (grey)\n";
    break;
  }

  Grid g;
  g.lonMin = c.lonMin;
  g.latMax = c.latMax;
  g.res = c.res;
  g.w = (int)std::lround((c.lonMax - c.lonMin) / c.res);
  g.h = (int)std::lround((c.latMax - c.latMin) / c.res);
  matchInputs(g, src);
  cv::Mat lights;
  if (!c.nightLights.empty()) {
    lights = cv::imread(c.nightLights, cv::IMREAD_GRAYSCALE);
    if (lights.empty()) std::cerr << c.name << ": cannot read night_lights " << c.nightLights << "\n";
  }
  Result res = compose(g, src, gradLut, primary.t, lights, c.nightStrength);
  if (c.lines) drawLines(r, g, res);

  // Crop to the columns any satellite sees.
  cv::Mat colAny;
  cv::reduce(res.cover, colAny, 0, cv::REDUCE_MAX);
  int x0 = 0, x1 = colAny.cols - 1;
  while (x0 < x1 && !colAny.at<uint8_t>(0, x0)) x0++;
  while (x1 > x0 && !colAny.at<uint8_t>(0, x1)) x1--;
  cv::Mat out = res.img.colRange(x0, x1 + 1).clone();

  std::string sats;
  for (auto& s : src) sats += (sats.empty() ? "" : " + ") + satName(s.cfg.satellite);
  std::string text = sats + "  " + c.title + "  " + stamp(primary.t, "%Y-%m-%d %H:%M UTC");
  if (!r.station.empty()) text += "  " + r.station;
  label(out, text);

  mkdirs(outDir);
  if (!writeJpeg(outFile, out, r.quality)) { std::cerr << "cannot write " << outFile << "\n"; return false; }
  std::string latestDir = r.root + "/" + r.output + "/" + c.name;
  cv::Mat web;
  if (out.cols > r.webWidth) cv::resize(out, web, cv::Size(r.webWidth, (int)std::lround(out.rows * double(r.webWidth) / out.cols)), 0, 0, cv::INTER_AREA);
  else web = out;
  // only move "latest" forward
  json prev;
  { std::ifstream pf(latestDir + "/latest.json"); if (pf.good()) { try { pf >> prev; } catch (...) {} } }
  if (prev.find("time_t") == prev.end() || prev["time_t"].get<long>() <= (long)primary.t) {
    writeJpeg(latestDir + "/latest.jpg", web, 85);
    json j;
    j["name"] = c.name;
    j["title"] = c.title;
    j["time"] = stamp(primary.t, "%Y-%m-%dT%H:%M:%SZ");
    j["time_t"] = (long)primary.t;
    j["file"] = outFile.substr(r.root.size() + 1);
    j["satellites"] = sats;
    for (auto& s : src) j["inputs"].push_back({{"satellite", s.cfg.satellite},
                                               {"time", stamp(s.file.t, "%Y-%m-%dT%H:%M:%SZ")},
                                               {"file", s.file.path.substr(r.root.size() + 1)}});
    std::ofstream jf(latestDir + "/latest.json.tmp");
    jf << j.dump(1) << "\n";
    jf.close();
    rename((latestDir + "/latest.json.tmp").c_str(), (latestDir + "/latest.json").c_str());
  }
  std::cout << "wrote " << outFile << "\n";
  return true;
}

void usage() {
  std::cerr << "Usage: goescomposite --config FILE [--time YYYY-MM-DDTHH:MM] [--only NAME] [--force] [--verbose]\n";
}

} // namespace

int main(int argc, char** argv) {
  std::string config, only, when;
  bool force = false;
  static struct option longOpts[] = {
    {"config", required_argument, 0, 'c'},
    {"time", required_argument, 0, 't'},
    {"only", required_argument, 0, 'o'},
    {"force", no_argument, 0, 'f'},
    {"verbose", no_argument, 0, 'v'},
    {"help", no_argument, 0, 'h'},
    {0, 0, 0, 0}};
  int ch;
  while ((ch = getopt_long(argc, argv, "c:t:o:fvh", longOpts, nullptr)) != -1) {
    switch (ch) {
      case 'c': config = optarg; break;
      case 't': when = optarg; break;
      case 'o': only = optarg; break;
      case 'f': force = true; break;
      case 'v': verbose = true; break;
      default: usage(); return ch == 'h' ? 0 : 1;
    }
  }
  if (config.empty()) { usage(); return 1; }

  Recipe r;
  try {
    r = loadRecipe(config);
  } catch (std::exception& e) {
    std::cerr << "goescomposite: " << e.what() << "\n";
    return 1;
  }

  time_t target = 0;
  if (!when.empty()) {
    struct tm tm = {};
    if (!strptime(when.c_str(), "%Y-%m-%dT%H:%M", &tm)) { std::cerr << "bad --time\n"; return 1; }
    target = timegm(&tm);
  }

  int made = 0;
  for (auto& c : r.composites) {
    if (!only.empty() && c.name != only) continue;
    std::vector<std::vector<Found>> lists;
    for (auto& in : c.inputs) lists.push_back(findImages(r, in.dir, in.pattern, r.days));
    if (lists[0].empty()) {
      if (verbose) std::cerr << c.name << ": no images in " << r.root << "/" << c.inputs[0].dir << "\n";
      continue;
    }
    int done = 0;
    for (auto& p : lists[0]) {
      if (target) {
        if (std::labs((long)(p.t - target)) > 600) continue;
      }
      try {
        if (makeOne(r, c, p, lists, force || target)) { made++; done++; }
      } catch (std::exception& e) {
        std::cerr << c.name << ": " << e.what() << "\n";
      }
      if (target ? done >= 1 : done >= r.backfill) break;
      // Only look at the newest few primary times; older ones that never
      // found their partner images are left alone.
      if (!target && (&p - &lists[0][0]) >= r.backfill + 4) break;
    }
  }
  if (verbose) std::cerr << "goescomposite: " << made << " image(s) made\n";
  return 0;
}
