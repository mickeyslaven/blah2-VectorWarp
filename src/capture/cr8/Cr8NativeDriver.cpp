/// @file Cr8NativeDriver.cpp
/// @brief Native libdlcr C-API binding for Dragon Labs CR-8.
/// @details When BLAH2_HAVE_LIBDLCR_LIBRARY is defined (libdlcr linked), binds
/// directly to the real C symbols declared in <dlcr.h>. When compiled without
/// the shared library (e.g. header-only host build), fails closed cleanly —
/// no mock driver ever lives in production source files.

#include "Cr8Api.h"

namespace blah2::cr8 {

#if defined(BLAH2_HAVE_DLCR_HEADER) && defined(BLAH2_HAVE_LIBDLCR_LIBRARY)
const DriverApi& native_driver_api() noexcept {
  static const DriverApi api{
    true,
    static_cast<double>(DLCR_SAMPLE_RATE),
    "native-libdlcr",
    &dlcr_list_devices,
    &dlcr_free_device_list,
    &dlcr_open,
    &dlcr_close,
    &dlcr_get_dev_info,
    &dlcr_start,
    &dlcr_stop,
    &dlcr_enable_channel,
    &dlcr_disable_channel,
    &dlcr_set_freq,
    &dlcr_set_lna_gain,
    &dlcr_set_mixer_gain,
    &dlcr_set_vga_gain,
    &dlcr_set_gain,
    &dlcr_set_clock_source
  };
  return api;
}
#else
const DriverApi& native_driver_api() noexcept {
  static const DriverApi api{
    false,
    static_cast<double>(DLCR_SAMPLE_RATE),
    "libdlcr-not-linked",
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr
  };
  return api;
}
#endif

}  // namespace blah2::cr8
