#pragma once
#include <stdint.h>
#include <stddef.h>
#include <cmath>

struct Mcp3208Command { uint8_t bytes[3]; };
constexpr Mcp3208Command mcp3208Command(uint8_t channel) {
  return {{uint8_t(0x06 | ((channel & 0x04) >> 2)),
           uint8_t((channel & 0x03) << 6), 0x00}};
}
struct SampleWindow {
  uint32_t count = 0;
  uint32_t sum = 0;
  uint64_t squares = 0;
  uint16_t minimum = 4095;
  uint16_t maximum = 0;
  void add(uint16_t sample) {
    ++count; sum += sample; squares += uint64_t(sample) * sample;
    if (sample < minimum) minimum = sample;
    if (sample > maximum) maximum = sample;
  }
  double mean() const { return count ? double(sum) / count : 0; }
  double rms() const {
    if (!count) return 0;
    const double dc = mean();
    const double variance = double(squares) / count - dc * dc;
    return std::sqrt(variance > 0 ? variance : 0);
  }
};
