#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

namespace displayscale {

// A scale of 1.0 means "about this many dpi"
// Deliberately above 96 as laptops and phones are read closer than a desk
// monitor 110 gives 2.0 on a 13" Retina panel (227 dpi) 1.5 on a 27" 4K (163
// dpi) and 1.0 on a 27" 1440p (109 dpi)
constexpr double kReferenceDpi = 110.0;
constexpr double kStep = 0.25;
constexpr double kMinScale = 1.0;
constexpr double kMaxScale = 4.0;

struct Display {
  std::string connector; // e.g "card1-eDP-1"
  int widthPx = 0;
  int heightPx = 0;
  double widthMm = 0; // 0 = unknown
  double heightMm = 0;
  bool internal = false; // built-in panel (eDP, LVDS, DSI)
};

struct Decision {
  double factor = 1.0;
  std::string why;
};

inline double snap(double raw) {
  return std::clamp(std::round(raw / kStep) * kStep, kMinScale, kMaxScale);
}

inline Decision decide(const Display &d) {
  char buf[200];
  if (d.widthPx <= 0 || d.heightPx <= 0)
    return {1.0, "no usable video mode"};

  if (d.widthMm > 0 && d.heightMm > 0) {
    const double dpi = std::hypot(d.widthPx, d.heightPx) /
                       std::hypot(d.widthMm, d.heightMm) * 25.4;
    // Projectors and KVMs report nonsense, dont trust it
    if (dpi >= 40 && dpi <= 700) {
      std::snprintf(buf, sizeof buf, "%s %dx%d on %.0fx%.0f mm = %.0f dpi",
                    d.connector.c_str(), d.widthPx, d.heightPx, d.widthMm,
                    d.heightMm, dpi);
      return {snap(dpi / kReferenceDpi), buf};
    }
  }

  // The kernel gave no believable physical size
  // A builtin panel this dense is a Retina class display; anything else stays
  // at 1
  if (d.internal && d.widthPx >= 2400) {
    std::snprintf(buf, sizeof buf,
                  "%s %dx%d, physical size unknown, dense built-in panel",
                  d.connector.c_str(), d.widthPx, d.heightPx);
    return {2.0, buf};
  }
  std::snprintf(buf, sizeof buf, "%s %dx%d, physical size unknown",
                d.connector.c_str(), d.widthPx, d.heightPx);
  return {1.0, buf};
}

namespace detail {

inline std::string firstLine(const std::filesystem::path &p) {
  std::ifstream f(p);
  std::string s;
  std::getline(f, s);
  return s;
}

inline std::vector<unsigned char> readEdid(const std::filesystem::path &p) {
  std::ifstream f(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

// Physical size in mm from an EDID base block, 0/0 if it has none
inline void edidSizeMm(const std::vector<unsigned char> &e, double &w,
                       double &h) {
  w = h = 0;
  if (e.size() < 128)
    return;
  static const unsigned char magic[8] = {0,    0xff, 0xff, 0xff,
                                         0xff, 0xff, 0xff, 0};
  if (!std::equal(magic, magic + 8, e.begin()))
    return;
  // First detailed timing descriptor, exact size in mm
  // A pixel clock of 0 would mean it is a text descriptor instead
  if (e[54] != 0 || e[55] != 0) {
    const int mw = e[66] | ((e[68] >> 4) << 8);
    const int mh = e[67] | ((e[68] & 0x0f) << 8);
    if (mw > 0 && mh > 0) {
      w = mw;
      h = mh;
      return;
    }
  }
  // Coarse size in cm (both 0, or one 0, means an aspect ratio) (as a fallback)
  if (e[21] > 0 && e[22] > 0) {
    w = e[21] * 10.0;
    h = e[22] * 10.0;
  }
}

inline bool isInternal(const std::string &type) {
  return type.rfind("eDP", 0) == 0 || type.rfind("LVDS", 0) == 0 ||
         type.rfind("DSI", 0) == 0;
}

} // namespace detail

// Looks at the connected connectors under root and returns the one most likely
// to be the screen, the builtin panel if there is one, else the first
inline std::optional<Display>
probe(const std::string &root = "/sys/class/drm") {
  namespace fs = std::filesystem;
  std::error_code ec;
  std::vector<Display> found;

  for (const auto &entry : fs::directory_iterator(root, ec)) {
    const std::string name = entry.path().filename().string(); // card1-eDP-1
    const auto dash = name.find('-');
    if (name.rfind("card", 0) != 0 || dash == std::string::npos)
      continue;
    if (detail::firstLine(entry.path() / "status") != "connected")
      continue;

    Display d;
    d.connector = name;
    // First line of "modes" is the preferred mode, which is what Qt picks too
    if (std::sscanf(detail::firstLine(entry.path() / "modes").c_str(), "%dx%d",
                    &d.widthPx, &d.heightPx) != 2)
      continue;
    d.internal = detail::isInternal(name.substr(dash + 1));
    detail::edidSizeMm(detail::readEdid(entry.path() / "edid"), d.widthMm,
                       d.heightMm);
    found.push_back(std::move(d));
  }
  if (found.empty())
    return std::nullopt;

  std::sort(found.begin(), found.end(), [](const Display &a, const Display &b) {
    if (a.internal != b.internal)
      return a.internal;
    return a.connector < b.connector;
  });
  return found.front();
}

} // namespace displayscale
