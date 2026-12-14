/// @file Cr8Api.h
/// @brief C-ABI adapter layer for the Dragon Labs CR-8 (libdlcr) driver.
/// @details Compiles directly against the real upstream <dlcr.h> header when
/// BLAH2_HAVE_DLCR_HEADER is enabled (both libdlcr v0.3.0 and cr8-host-preview
/// headers share identical C-ABI types and async callback signatures, differing
/// in DLCR_SAMPLE_RATE: 25e6 in v0.3.0 vs 12.5e6 complex in cr8-host-preview).
/// No mock implementation lives in production source files.

#ifndef BLAH2_CAPTURE_CR8_API_H
#define BLAH2_CAPTURE_CR8_API_H

#include <cstddef>
#include <cstdint>

#if defined(BLAH2_HAVE_DLCR_HEADER)
#include <dlcr.h>
#else
#include <stdbool.h>
#define DLCR_CHANNEL_COUNT 8
#define DLCR_SERIAL_LEN 16
#define DLCR_SAMPLE_RATE 12.5e6

#ifdef __cplusplus
extern "C" {
#endif

struct dlcr;
typedef struct dlcr dlcr_t;

struct dlcr_info {
  char serial[DLCR_SERIAL_LEN + 1];
};
typedef struct dlcr_info dlcr_info_t;

struct dlcr_dev_info {
  uint8_t hw_ver_major;
  uint8_t hw_ver_minor;
  uint8_t fw_ver_major;
  uint8_t fw_ver_minor;
  uint8_t fw_ver_build;
};
typedef struct dlcr_dev_info dlcr_dev_info_t;

enum dlcr_channel {
  DLCR_CHAN_NONE = 0x00,
  DLCR_CHAN_1 = (1 << 0),
  DLCR_CHAN_2 = (1 << 1),
  DLCR_CHAN_3 = (1 << 2),
  DLCR_CHAN_4 = (1 << 3),
  DLCR_CHAN_5 = (1 << 4),
  DLCR_CHAN_6 = (1 << 5),
  DLCR_CHAN_7 = (1 << 6),
  DLCR_CHAN_8 = (1 << 7),
  DLCR_CHAN_ALL = 0xFF
};
typedef enum dlcr_channel dlcr_channel_t;

enum dlcr_clock {
  DLCR_CLOCK_INTERNAL = 0x00,
  DLCR_CLOCK_EXTERNAL = 0x01
};
typedef enum dlcr_clock dlcr_clock_t;

#pragma pack(push, 1)
struct dlcr_complex {
  float re;
  float im;
};
typedef struct dlcr_complex dlcr_complex_t;
#pragma pack(pop)

typedef void (*dlcr_callback_t)(dlcr_complex_t* samples[DLCR_CHANNEL_COUNT],
  size_t count, size_t drops, void* ctx);

#ifdef __cplusplus
}
#endif
#endif

static_assert(DLCR_CHANNEL_COUNT == 8,
  "Dragon Labs CR-8 adapter requires DLCR_CHANNEL_COUNT == 8");
static_assert(sizeof(dlcr_complex_t) == 2 * sizeof(float),
  "Dragon Labs CR-8 dlcr_complex_t must be packed two-float complex");
static_assert(offsetof(dlcr_complex_t, re) == 0 &&
  offsetof(dlcr_complex_t, im) == sizeof(float),
  "Dragon Labs CR-8 dlcr_complex_t must lay out {re, im}");

namespace blah2::cr8 {

/// Dispatch table mirroring the public <dlcr.h> C API one-to-one.
struct DriverApi {
  bool available = false;
  double declaredSampleRateHz = static_cast<double>(DLCR_SAMPLE_RATE);
  const char* bindingDescription = "unavailable";

  int (*list_devices)(dlcr_info_t** devices) = nullptr;
  void (*free_device_list)(dlcr_info_t* devices) = nullptr;
  int (*open)(dlcr_t** dev, const char* serial) = nullptr;
  void (*close)(dlcr_t* dev) = nullptr;
  void (*get_dev_info)(dlcr_t* dev, dlcr_dev_info_t* info) = nullptr;
  int (*start)(dlcr_t* dev, size_t buffer_size, dlcr_callback_t callback, void* ctx) = nullptr;
  int (*stop)(dlcr_t* dev) = nullptr;
  int (*enable_channel)(dlcr_t* dev, dlcr_channel_t channels) = nullptr;
  int (*disable_channel)(dlcr_t* dev, dlcr_channel_t channels) = nullptr;
  int (*set_freq)(dlcr_t* dev, dlcr_channel_t channels, double freq, bool coherent) = nullptr;
  int (*set_lna_gain)(dlcr_t* dev, dlcr_channel_t channels, int gain) = nullptr;
  int (*set_mixer_gain)(dlcr_t* dev, dlcr_channel_t channels, int gain) = nullptr;
  int (*set_vga_gain)(dlcr_t* dev, dlcr_channel_t channels, int gain) = nullptr;
  int (*set_gain)(dlcr_t* dev, dlcr_channel_t channels, int gain) = nullptr;
  int (*set_clock_source)(dlcr_t* dev, dlcr_clock_t clock) = nullptr;
};

/// Returns the native libdlcr driver table when compiled & linked against
/// libdlcr; otherwise returns a fail-closed unavailable descriptor.
const DriverApi& native_driver_api() noexcept;

/// Build a dlcr_channel_t bitmask for channels [0, channelCount).
inline dlcr_channel_t channel_mask_for_count(std::size_t channelCount) noexcept {
  if (channelCount == 0 || channelCount > DLCR_CHANNEL_COUNT) {
    return DLCR_CHAN_NONE;
  }
  if (channelCount == DLCR_CHANNEL_COUNT) {
    return DLCR_CHAN_ALL;
  }
  unsigned mask = 0;
  for (std::size_t ch = 0; ch < channelCount; ++ch) {
    mask |= (1u << ch);
  }
  return static_cast<dlcr_channel_t>(mask);
}

}  // namespace blah2::cr8

#endif
