#pragma once
#include <array>
#include <cstdint>

// Observed NC8 CUT geometry, 2026-11-29. No identities, ADS-B or target truth.
// 32 distinct row/motion/beam groups, 31 rows, 22 motions, seven used beams.
namespace adaptive_mixed_fixture {
struct Cut { uint32_t row, column, beam; int8_t delay, doppler; };
inline constexpr std::array<Cut, 32> cuts{{
  {237,31,1,0,-3}, {495,51,12,-1,1}, {516,316,7,0,-2}, {234,392,7,-2,1},
  {415,420,6,2,-4}, {573,225,7,0,4}, {532,454,7,1,-2}, {25,188,12,0,-3},
  {108,155,5,2,1}, {588,141,7,0,4}, {113,139,7,0,3}, {514,317,5,-2,0},
  {105,139,7,2,-1}, {472,503,4,1,1}, {9,193,7,-2,1}, {452,283,6,0,-4},
  {69,247,7,1,-3}, {403,104,5,2,-1}, {524,327,10,1,-4}, {587,301,6,-2,2},
  {236,373,7,0,4}, {474,163,7,2,-4}, {287,497,1,2,0}, {593,300,12,-2,0},
  {485,484,7,0,1}, {182,402,4,2,-4}, {94,425,7,1,3}, {161,190,10,2,2},
  {438,291,10,1,-2}, {593,482,7,-1,4}, {547,125,12,2,0}, {536,409,7,-2,-1}
}};
inline constexpr uint32_t rows = 601, columns = 511, channels = 5, beams = 12;
inline constexpr uint32_t sampleRate = 2400000, hopSamples = 1199600, correlation = 1996;
inline constexpr uint64_t phaseOriginTwiceSamples = 1197600;
inline constexpr double delayDrift = -0.002357563850687623;
}
