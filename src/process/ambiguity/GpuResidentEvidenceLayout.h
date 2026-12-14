#pragma once
#include <cstddef>
#include <cstdint>
namespace blah2::resident::evidence {
namespace ready {
constexpr size_t bytes=4096;
constexpr size_t header=0;
constexpr size_t allocation=256;
constexpr size_t cpuProof=1088;
constexpr size_t referenceStatus=1408;
constexpr size_t residentStatus=1472;
constexpr size_t times=1536;
constexpr size_t shape=1600;
constexpr size_t anchor=1664,anchorBytes=64;
constexpr size_t whitening=1824,whiteningBytes=80;
}
namespace prepared {
constexpr size_t bytes=86800;
constexpr size_t header=0;
constexpr size_t allocation=256;
constexpr size_t cpuProof=1088;
constexpr uint64_t fixedBlocks=1ULL<<13;
constexpr size_t fixedIqBytes=1408;
constexpr size_t nativeReference=1408;
constexpr size_t residentFinalStatus=1536;
constexpr size_t postprocessStatus=1600;
constexpr size_t trackerPreparedStatus=1728;
constexpr size_t trackerDiagnostics=2000,trackerDiagnosticsCapacity=320;
constexpr size_t times=2320;
constexpr size_t nativeBatches=2448;
constexpr size_t hostSummary=4496;
constexpr size_t hostIntervals=4624;
constexpr size_t submitThreads=53776;
constexpr size_t submitCapacity=512,submitContext=submitThreads+64*submitCapacity;
static_assert(submitContext+256==bytes);
}
namespace control {
constexpr size_t bytes=512;
}
namespace device {
constexpr size_t bytes=512;
}
inline constexpr const char* labels[]={nullptr,"captured.upload","captured.submit","captured.status_outputs","captured.commit","captured.query_log","supplied.prepare","radar.upload","radar.native_reference","radar.pack","radar.native_batch","radar.subtract_pack","radar.filtered_tail_copy","radar.batch_query_log","radar.ambiguity_postprocess_submit","radar.map_status_copy","radar.tracker_prepare","radar.tracker_copy","radar.postprocess_copy","radar.postprocess_query_log","radar.end_frame","radar.result_query_log","vkQueueSubmit","vkWaitForFences","vkResetFences","query.read"};
// SHA-256 of the following exact UTF-8 layout identity without a newline.
// VectorWarp resident evidence ABI24; predecessor=b3fa618be5ee8c39cd203b23edcf42a310483fa3298642dbb9a3a9fab45d938b; configSchema=11; readyWhitening=1824+80B
inline constexpr uint8_t schemaHash[]={0xce,0xd8,0x07,0x64,0x2d,0xf3,0xbd,0x7f,0x99,0x60,0x8f,0xa7,0x94,0x9c,0x77,0xe8,0x41,0x91,0xc5,0xcf,0x51,0x14,0x4c,0xe2,0xeb,0xc2,0xfb,0x9d,0x32,0x1d,0x62,0x09};
}
