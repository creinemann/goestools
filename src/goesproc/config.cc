#include "config.h"

#include <iostream>
#include <sstream>
#include <toml/toml.h>

#include <util/string.h>

#ifndef CV_VERSION_EPOCH
#if CV_VERSION_MAJOR >= 4
#include <opencv2/imgcodecs/legacy/constants_c.h>
#endif
#endif

using namespace nlohmann;
using namespace util;

namespace {

std::tuple<float, float, float> parseHexColor(const std::string& c) {
  if (c.at(0) != '#') {
    return std::make_tuple(1.0, 1.0, 1.0);
  }

  std::stringstream t;
  unsigned int ti;
  float r, g, b;

  t << std::hex << c.substr(1);
  t >> ti;

  if (c.length() == 4) {
    // #xxx style
    r = ((ti & 0xF00) >> 8) / 15.0;
    g = ((ti & 0xF0) >> 4) / 15.0;
    b = (ti & 0xF) / 15.0;
  } else if (c.length() == 7) {
    // #xxxxxx style
    r = ((ti & 0xFF0000) >> 16) / 255.0;
    g = ((ti & 0xFF00) >> 8) / 255.0;
    b = (ti & 0xFF) / 255.0;
  } else {
    throw std::runtime_error("Invalid hex color code: " + c);
  }

  return std::make_tuple(r, g, b);
}

Config::Map loadMap(const toml::Value* v, Config& config) {
  Config::Map out;

  // Check that goestools was compiled with proj support.
#ifndef HAS_PROJ
  throw std::runtime_error(
    "The configuration file includes directives to add a map overlay, "
    "but goesproc was compiled without the proj library. "
    "Make sure to install the proj library before compiling goesproc, "
    "and look for a message saying 'Found proj' when running cmake. "
    "Install proj on Debian/Ubuntu/Raspbian by running: "
    "'sudo apt-get install -y libproj-dev'."
    );
#endif

  auto path = v->find("path");
  if (path) {
    out.path = path->as<std::string>();
  }

  // Sanity check
  if (out.path.empty()) {
    throw std::runtime_error("Map does not specify a path");
  }

  // Load from cache or from disk
  out.geo = config.loadJSON(out.path);

  // Double check that this is a feature collection
  if (out.geo->at("type") != "FeatureCollection") {
    throw std::runtime_error("Expected GeoJSON to be of type FeatureCollection");
  }

  float r = 1.0;
  float g = 1.0;
  float b = 1.0;
  auto color = v->find("color");
  if (color) {
    std::tie(r, g, b) = parseHexColor(color->as<std::string>());
  }
  out.color = cv::Scalar(255 * b, 255 * g, 255 * r);

  return out;
}

bool loadHandlers(const toml::Value& v, Config& out) {
  auto ths = v.find("handler");
  if (!ths || ths->size() == 0) {
    out.ok = false;
    out.error = "No handlers found";
    return false;
  }

  for (size_t i = 0; i < ths->size(); i++) {
    auto th = ths->find(i);

    Config::Handler h;
    h.type = th->get<std::string>("type");

    // Singular product was renamed to "origin", to accommodate
    // filtering by GOES-R ABI Level 2+ __products__. If we see it
    // anyway, assume we're dealing with an older configuration, and
    // load it into the "origin" field for backwards compatibility.
    {
      const auto deprecated_product = th->find("product");
      if (deprecated_product) {
        h.origin = deprecated_product->as<std::string>();
      }
    }

    {
      const auto origin = th->find("origin");
      if (origin) {
        if (!h.origin.empty()) {
          out.ok = false;
          out.error =
            "You specified both \"product\" and \"origin\". "
            "The \"product\" field was renamed to \"origin\". "
            "Please update your configuration file accordingly.";
          return false;
        }
        h.origin = origin->as<std::string>();
      }
    }

    {
      // Plural products is used for GOES-R ABI Level 2+ product files.
      auto products = th->find("products");
      if (products) {
        h.products = products->as<std::vector<std::string>>();
      }
    }

    // Singular region is the old way to filter
    auto region = th->find("region");
    if (region) {
      h.regions.push_back(region->as<std::string>());
    }

    // Plural regions is the new way to filter
    auto regions = th->find("regions");
    if (regions) {
      h.regions = regions->as<std::vector<std::string>>();
    }

    auto channels = th->find("channels");
    if (channels) {
      h.channels = channels->as<std::vector<std::string>>();
    }

    auto tol = th->find("time_tolerance");
    if (tol) {
      h.timeTolerance = tol->as<int>();
    }

    auto dir = th->find("dir");
    if (dir) {
      h.dir = dir->as<std::string>();
    } else {
      // Fall back on "directory"
      dir = th->find("directory");
      if (dir) {
        h.dir = dir->as<std::string>();
      } else {
        h.dir = ".";
      }
    }

    auto format = th->find("format");
    if (format) {
      h.format = format->as<std::string>();
    } else {
      h.format = "png";
    }

    auto json = th->find("json");
    if (json) {
      h.json = json->as<bool>();
    }

    auto dcsFilter = th->find("filter");
    if (dcsFilter) {
      h.dcsFilter = dcsFilter->as<std::string>();
    }
    auto dcsAll = th->find("all");
    if (dcsAll) {
      h.dcsAll = dcsAll->as<bool>();
    }
    auto dcsMissed = th->find("missed");
    if (dcsMissed) {
      h.dcsMissed = dcsMissed->as<bool>();
    }
    auto dcsKeep = th->find("keep_days");
    if (dcsKeep) {
      h.dcsKeepDays = dcsKeep->as<int>();
    }

    auto crop = th->find("crop");
    if (crop) {
      auto vs = crop->as<std::vector<int>>();
      if (vs.size() != 4) {
        out.ok = false;
        out.error = "Expected \"crop\" to hold 4 integers";
        return false;
      }

      h.crop.minColumn = vs[0];
      h.crop.maxColumn = vs[1];
      h.crop.minLine = vs[2];
      h.crop.maxLine = vs[3];

      if (h.crop.width() < 1) {
        out.ok = false;
        out.error = "Expected \"crop\" to have positive width";
        return false;
      }

      if (h.crop.height() < 1) {
        out.ok = false;
        out.error = "Expected \"crop\" to have positive height";
        return false;
      }
    }

    auto remap = th->find("remap");
    if (remap) {
      auto trs = remap->as<toml::Table>();
      for (const auto& it : trs) {
        auto channel = toUpper(it.first);
        auto path = it.second.get<std::string>("path");
        auto img = cv::imread(path, cv::IMREAD_UNCHANGED);
        if (!img.data) {
          out.ok = false;
          out.error = "Unable to load image at: " + path;
          return false;
        }
        if (img.total() != 256) {
          out.ok = false;
          out.error = "Expected channel remap image to have 256 pixels";
          return false;
        }

        h.remap[channel] = img;
      }
    }

    auto gradient = th->find("gradient");
    if (gradient) {
      auto trs = gradient->as<toml::Table>();
      for (const auto& it : trs) {
        auto channel = toUpper(it.first);
        auto interpolation = it.second.find("interpolation");

        if (interpolation) {
          if (0 == interpolation->as<std::string>().compare("hsv")) {
            h.lerptype = LERP_HSV;
          } else if (0 == interpolation->as<std::string>().compare("rgb")) {
            h.lerptype = LERP_RGB;
          } else {
            out.ok = false;
            out.error = "Unknown gradient interpolation type (supported types are \"rgb\" and \"hsv\")";
            return false;
          }
        }

        Gradient grad;
        auto points = it.second.get<toml::Array>("points");
        for (const auto& point : points) {
          auto units = point.find("units");
          if (!units) units = point.find("u");

          // HTML-style #xxxxxx or #xxx color definition
          auto color = point.find("color");
          if (!color) color = point.find("c");

          // ... or RGB components (0-1 or 0-255)
          auto red = point.find("r");
          auto green = point.find("g");
          auto blue = point.find("b");

          // ... or HSV components (from 0-1 or 0-360[hue] and 0-100[sat/val])
          auto hue = point.find("h");
          auto sat = point.find("s");
          auto val = point.find("v");

          float r, g, b;
          r = g = b = -1;

          if (!units || !units->isNumber()) {
            out.ok = false;
            out.error = "Expected numeric units field in gradient point";
            return false;
          }

          // Hex color code takes precedence over individual RGB color components.
          if (color && color->is<std::string>()) {
            std::tie(r, g, b) = parseHexColor(color->as<std::string>());
          } else if (red && green && blue) {
            r = red->asNumber();
            g = green->asNumber();
            b = blue->asNumber();
          }

          if (r >= 0 && g >= 0 && b >= 0) {
            auto newpoint = GradientPoint::fromRGB(units->asNumber(), r, g, b);
            grad.addPoint(newpoint);
          } else if (hue && sat && val) {
            // Use HSV components if defined and RGB not available
            auto newpoint = GradientPoint::fromHSV(units->asNumber(),
                                                   hue->asNumber(),
                                                   sat->asNumber(),
                                                   val->asNumber());
            grad.addPoint(newpoint);
          } else {
            out.ok = false;
            out.error = "Invalid color in gradient point";
            return false;
          }
        }
        h.gradient[channel] = grad;
      }
    }

    auto lut = th->find("lut");
    if (lut) {
      auto path = lut->get<std::string>("path");
      auto img = cv::imread(path);
      if (!img.data) {
        out.ok = false;
        out.error = "Unable to load image at: " + path;
        return false;
      }
      if (img.total() != (256 * 256)) {
        out.ok = false;
        out.error = "Expected false color table to have 256x256 pixels";
        return false;
      }

      h.lut = img;
    }

    auto tgeo = th->find("geocolor");
    if (tgeo) {
      h.geocolor.path = tgeo->get<std::string>("path");
      auto sat = tgeo->find("satellite");
      if (sat) {
        h.geocolor.satellite = sat->as<std::string>();
      }
      auto strength = tgeo->find("strength");
      if (strength) {
        h.geocolor.strength = strength->is<int>() ? strength->as<int>() : strength->as<double>();
      }
      if (h.geocolor.satellite.empty()) {
        out.ok = false;
        out.error = "geocolor needs satellite = \"goes19\", \"goes18\" or \"himawari9\"";
        return false;
      }
      auto test = cv::imread(h.geocolor.path + "/" + h.geocolor.satellite + "_land.png", cv::IMREAD_GRAYSCALE);
      if (!test.data) {
        out.ok = false;
        out.error = "geocolor: no " + h.geocolor.satellite + "_land.png in " + h.geocolor.path;
        return false;
      }
    }

    auto tfus = th->find("geofusion");
    if (tfus) {
      h.geofusion.enabled = true;
      auto strength = tfus->find("strength");
      if (strength) {
        h.geofusion.strength = strength->is<int>() ? strength->as<int>() : strength->as<double>();
      }
      auto table = tfus->find("table");
      if (table) {
        h.geofusion.table = table->as<std::string>();
        h.geofusionTable = cv::imread(h.geofusion.table, cv::IMREAD_COLOR);
        if (!h.geofusionTable.data || h.geofusionTable.total() != 256) {
          out.ok = false;
          out.error = "geofusion: table must be a 256 pixel color image: " + h.geofusion.table;
          return false;
        }
      }
    }

    auto filename = th->find("filename");
    if (filename) {
      // To keep this readable, it can be specified as a list.
      // The resulting value is the concatenation of elements.
      if (filename->is<toml::Array>()) {
        for (const auto& str : filename->as<std::vector<std::string>>()) {
          h.filename += str;
        }
      } else {
        h.filename = filename->as<std::string>();
      }
    }

    auto tmaps = th->find("map");
    if (tmaps && tmaps->size() > 0) {
      for (size_t j = 0; j < tmaps->size(); j++) {
        h.maps.push_back(loadMap(tmaps->find(j), out));
      }
    }

    // Sanity check
    if (h.geocolor.enabled() && !h.lut.data) {
      out.ok = false;
      out.error = "geocolor works on a false color handler: also set [handler.lut]";
      return false;
    }

    if (h.geofusion.enabled && !h.geocolor.enabled()) {
      out.ok = false;
      out.error = "geofusion goes on top of GeoColor: also set [handler.geocolor]";
      return false;
    }

    if (h.lut.data && h.channels.size() != 2) {
      out.ok = false;
      out.error = "Using a false color table requires selecting 2 channels";
      return false;
    }

    // Default the products filter to "cmip" for backwards compatibility.
    if (h.products.empty()) {
      h.products.emplace_back("cmip");
    }

    out.handlers.push_back(h);
  }

  return true;
}

} // namespace

// ---------------------------------------------------------------------------
// USRadioguy: USRG_GeoColor and USRG_GeoFusion are made automatically for
// every satellite this config processes (GOES-18, GOES-19, Himawari-9), using
// the data installed with goestools. A config that already has its own
// GeoColor / GeoFusion handler for a satellite keeps it, and nothing is
// added twice. Turn the automatic images off with:
//
//   [usradioguy]
//   geocolor = false
//
#ifndef GOESTOOLS_SHARE_DIR
#define GOESTOOLS_SHARE_DIR "/usr/local/share/goestools"
#endif

namespace {

Gradient defaultCh13Gradient() {
  // Same colors as the USRadioguy ch13_enhanced images (Kelvin)
  const std::vector<std::pair<float, const char*>> pts = {
    {333, "#000000"}, {273, "#b9b9b9"}, {263, "#eaeaea"}, {253, "#00ffff"},
    {238, "#0000ff"}, {237.999, "#000080"}, {235, "#003300"}, {230, "#008000"},
    {222, "#ffff00"}, {208, "#ff0000"}, {198, "#ff7f7f"}, {193.15, "#800080"},
    {188, "#301030"}, {178, "#ffffff"}};
  Gradient g;
  for (const auto& p : pts) {
    float r, gg, b;
    std::tie(r, gg, b) = parseHexColor(p.second);
    g.addPoint(GradientPoint::fromRGB(p.first, r, gg, b));
  }
  return g;
}

void addAutoGeoColor(const toml::Value& v, Config& out) {
  auto opt = v.find("usradioguy");
  if (opt) {
    auto on = opt->find("geocolor");
    if (on && on->is<bool>() && !on->as<bool>()) {
      return;
    }
  }

  const std::string share = std::string(GOESTOOLS_SHARE_DIR) + "/usradioguy";
  struct Sat { const char* origin; const char* name; const char* prefix; bool himawari; };
  const std::vector<Sat> sats = {
    {"goes19", "goes19", "goes19", false},
    {"goes18", "goes18", "goes18", false},
    {"himawari8", "himawari9", "Himawari9", true},
  };

  std::vector<Config::Handler> add;
  for (const auto& sat : sats) {
    bool used = false, haveGeo = false, haveFusion = false;
    for (const auto& h : out.handlers) {
      if (h.type != "image" || h.origin != sat.origin) continue;
      used = true;
      if (h.geofusion.enabled) haveFusion = true;
      else if (h.geocolor.enabled()) haveGeo = true;
    }
    if (!used || (haveGeo && haveFusion)) continue;

    Config::Handler h;
    h.type = "image";
    h.origin = sat.origin;
    h.regions = { "fd" };
    h.format = "jpg";
    h.geocolor.path = share + "/geocolor";
    h.geocolor.satellite = sat.name;
    h.geocolor.strength = 1.0f;
    if (sat.himawari) {
      h.channels = { "vs", "ir" };
      h.remap["VS"] = cv::imread(share + "/himawari9_vs_curve.png", cv::IMREAD_UNCHANGED);
      h.remap["IR"] = cv::imread(share + "/himawari9_ir_curve.png", cv::IMREAD_UNCHANGED);
      h.lut = cv::imread(share + "/himawari9_night_lut.png", cv::IMREAD_COLOR);
    } else {
      h.channels = { "ch02", "ch13" };
      h.remap["CH02"] = cv::imread(share + "/usradioguy_ch02_curve.png", cv::IMREAD_UNCHANGED);
      h.lut = cv::imread(share + "/usradioguy_lut.png", cv::IMREAD_COLOR);
      h.gradient["CH13"] = defaultCh13Gradient();
    }
    bool ok = h.lut.data != nullptr;
    for (const auto& r : h.remap) ok = ok && r.second.data != nullptr && r.second.total() == 256;
    ok = ok && cv::imread(h.geocolor.path + "/" + sat.name + "_land.png", cv::IMREAD_GRAYSCALE).data;
    if (!ok) {
      std::cerr << "USRG_GeoColor: data not found in " << share
                << " (run make install); no automatic GeoColor for " << sat.name << std::endl;
      continue;
    }
    const std::string base = std::string("./") + sat.name + "/{region:short|lower}/";
    if (!haveGeo) {
      Config::Handler g = h;
      g.gradient.clear();
      g.dir = base + "USRG_GeoColor/{time:%Y-%m-%d}";
      g.filename = std::string(sat.prefix) + "_{region:short}_USRG_GeoColor_{time:%Y%m%dT%H%M%SZ}";
      add.push_back(g);
    }
    if (!haveFusion) {
      Config::Handler f = h;
      f.geofusion.enabled = true;
      f.geofusion.strength = 0.75f;
      if (sat.himawari) {
        f.geofusion.table = share + "/himawari9_geofusion_table.png";
        f.geofusionTable = cv::imread(f.geofusion.table, cv::IMREAD_COLOR);
        if (!f.geofusionTable.data || f.geofusionTable.total() != 256) {
          std::cerr << "USRG_GeoFusion: " << f.geofusion.table << " not found; no automatic GeoFusion for Himawari-9" << std::endl;
          continue;
        }
      }
      f.dir = base + "USRG_GeoFusion/{time:%Y-%m-%d}";
      f.filename = std::string(sat.prefix) + "_{region:short}_USRG_GeoFusion_{time:%Y%m%dT%H%M%SZ}";
      add.push_back(f);
    }
  }
  for (auto& h : add) {
    out.handlers.push_back(std::move(h));
  }
}

} // namespace

Config Config::load(const std::string& file) {
  Config out;

  auto pr = toml::parseFile(file);
  if (!pr.valid()) {
    out.ok = false;
    out.error = pr.errorReason;
    return out;
  }

  try {
    loadHandlers(pr.value, out);
    if (out.ok) {
      addAutoGeoColor(pr.value, out);
    }
  } catch (std::runtime_error& e) {
    out.ok = false;
    out.error = e.what();
  }

  return out;
}

Config::Config() : ok(true) {
}

std::shared_ptr<const json> Config::loadJSON(const std::string& path) {
  auto it = json_.find(path);
  if (it == json_.end()) {
    // Open file
    std::ifstream f(path);
    if (!f.good()) {
      std::stringstream ss;
      ss << "Unable to open file at: " << path << " (" << strerror(errno) << ")";
      throw std::runtime_error(ss.str());
    }

    // Load JSON from file
    json object;
    f >> object;

    // Update cache
    auto ptr = std::make_shared<const json>(std::move(object));
    std::tie(it, std::ignore) = json_.emplace(path, std::move(ptr));
  }

  return it->second;
}
