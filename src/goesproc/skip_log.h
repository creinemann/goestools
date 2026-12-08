#pragma once

#include <ctime>
#include <string>

class FileWriter;

// USRadioguy (Dec 2026): two-channel colour images (false colour, GeoColor,
// GeoFusion) pair band 2 and band 13 of one scan by their start times. When a
// band has to be dropped because its partner never arrived, or arrived stamped
// with a different time (NOAA's rebroadcast sometimes stamps one band minutes
// off), the skip is recorded in <out>/<satellite>/colour-skips.json so the
// website can show it. Several handlers dropping the same pair share one entry.
void recordColourSkip(
  FileWriter& fileWriter,
  const std::string& handlerDir,
  const std::string& region,
  const std::string& channelA, time_t timeA,
  const std::string& channelB, time_t timeB);
