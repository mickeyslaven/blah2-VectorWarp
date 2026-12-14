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
// VectorWarp resident evidence ABI23; predecessor=fba13c0547f41fcbbb7de42fa5a1937762df4e0af676a3615bed8968af08782a; configSchema=11; atscRemodClutterAuto=flag256+metrics16B
inline constexpr uint8_t schemaHash[]={0xb3,0xfa,0x61,0x8b,0xe5,0xee,0x8c,0x39,0xcd,0x20,0x3b,0x23,0xed,0xcf,0x42,0xa3,0x10,0x48,0x3f,0xa3,0x29,0x86,0x42,0xdb,0xb9,0xa3,0xa9,0xfa,0xb4,0x5d,0x93,0x8b};
}
