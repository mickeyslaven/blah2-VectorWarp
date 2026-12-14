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
// VectorWarp resident evidence ABI22; predecessor=c4bc7534e1eedbf8930f16098ed89e6562843bc0d860f5dc672ea28ef1e9a97f; configSchema=10; readySourceFrontendAt1728=88B; compactOutput=omitDisplay+realOnlyFused
inline constexpr uint8_t schemaHash[]={0xfb,0xa1,0x3c,0x05,0x47,0xf4,0x1f,0xcb,0xbb,0x7d,0xe4,0x2f,0xa5,0xa1,0x93,0x77,0x62,0xdf,0x4e,0x0a,0xf6,0x76,0xa3,0x61,0x5b,0xed,0x89,0x68,0xaf,0x08,0x78,0x2a};
}
