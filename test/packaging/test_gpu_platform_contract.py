#!/usr/bin/env python3
"""Build policy and bounded compiler checks; no GPU, SDR, or installed service."""
import pathlib
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]


@unittest.skipUnless(shutil.which("cmake"), "CMake is required")
class GpuPlatformPolicyTest(unittest.TestCase):
    def policy(self, system, gpu="AUTO", advanced="AUTO"):
        with tempfile.TemporaryDirectory(prefix="vectorwarp-gpu-policy-") as temp:
            script = pathlib.Path(temp) / "policy.cmake"
            script.write_text(
                f'include("{ROOT}/cmake/GpuPlatformPolicy.cmake")\n'
                'blah2_gpu_platform_policy("${platform}" "${gpu}" "${advanced}" resident resident_reason wideband wideband_reason)\n'
                'message(STATUS "resident=${resident}; resident_reason=${resident_reason}; wideband=${wideband}; wideband_reason=${wideband_reason}")\n'
            )
            return subprocess.run(
                ["cmake", f"-Dplatform={system}", f"-Dgpu={gpu}",
                 f"-Dadvanced={advanced}", "-P", str(script)],
                capture_output=True, text=True, timeout=10,
            )

    def test_linux_native_modules_require_runtime_qualification(self):
        for gpu, advanced in (("AUTO", "AUTO"), ("ON", "AUTO"), ("AUTO", "ON")):
            with self.subTest(gpu=gpu, advanced=advanced):
                result = self.policy("Linux", gpu, advanced)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("resident=TRUE", result.stdout)
                self.assertIn("wideband=TRUE", result.stdout)
                self.assertIn("runtime-qualified FP32/FP64 compute device", result.stdout)
                self.assertIn("runtime-qualified FP32 compute device", result.stdout)
                self.assertNotIn("shaderFloat64", result.stdout)
                self.assertNotIn("Linux-only", result.stdout)

    def test_macos_builds_resident_and_wideband_fp32_modules(self):
        for gpu, advanced in (("AUTO", "AUTO"), ("ON", "AUTO"), ("AUTO", "ON")):
            with self.subTest(gpu=gpu, advanced=advanced):
                result = self.policy("Darwin", gpu, advanced)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("resident=TRUE", result.stdout)
                self.assertIn("wideband=TRUE", result.stdout)
                self.assertIn("requires Vulkan/MoltenVK, glslang, VkFFT and a runtime-qualified FP32 compute device", result.stdout)
                self.assertNotIn("shaderFloat64", result.stdout)
                self.assertNotIn("Linux-only", result.stdout)

    def test_required_native_module_rejects_unsupported_platforms(self):
        for system in ("Windows", "FreeBSD"):
            with self.subTest(system=system):
                result = self.policy(system, "ON", "ON")
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("BLAH2_GPU_ADVANCED=ON cannot be satisfied", result.stderr)
                self.assertIn(f"unsupported on {system}", result.stderr)

    def test_cpu_and_stage_only_builds_are_explicit(self):
        for system, gpu, advanced, reason in (
            ("Linux", "OFF", "AUTO", "BLAH2_GPU=OFF"),
            ("Darwin", "OFF", "AUTO", "BLAH2_GPU=OFF"),
            ("Linux", "ON", "OFF", "BLAH2_GPU_ADVANCED=OFF"),
        ):
            with self.subTest(system=system, gpu=gpu, advanced=advanced):
                result = self.policy(system, gpu, advanced)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("resident=FALSE", result.stdout)
                self.assertIn("wideband=FALSE", result.stdout)
                self.assertIn(reason, result.stdout)
        result = self.policy("Linux", "OFF", "ON")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("disabled by BLAH2_GPU=OFF", result.stderr)

    def test_invalid_option_values_fail_configuration(self):
        for gpu, advanced, option in (
            ("on", "AUTO", "BLAH2_GPU"),
            ("ON", "required", "BLAH2_GPU_ADVANCED"),
        ):
            result = self.policy("Linux", gpu, advanced)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(f"{option} must be AUTO, ON or OFF", result.stderr)


class GpuBuildContractTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("c++"), "C++ compiler required for fold phase contract")
    def test_folded_channelizer_uses_exact_bounded_modular_phase(self):
        source = (ROOT / "core/GpuWidebandStage.private.h").read_text()
        shader = source.split('constexpr const char* foldedProductSource=R"glsl(', 1)[1].split(')glsl";', 1)[0]
        function = re.search(r"uint foldPhaseAdvance\([^}]+}", shader).group()
        self.assertIn("phase=foldPhaseAdvance(phase,step,p.fft)", shader)
        self.assertIn("foldTurn=turns[p.foldRoots+phase]", shader)
        self.assertNotRegex(shader, r"\b(?:sin|cos|inversesqrt)\(")
        self.assertIn("channelizer::mixerTurn(index,-1,fft_)", source)
        self.assertIn("total*8>context_.candidate.properties.limits.maxStorageBufferRange", source)
        fixture = r'''
#include "process/conditioning/SamplePhase.h"
#include <cassert>
#include <limits>
using uint=uint32_t;
''' + function + r'''
int main() {
  for(uint decimation:{2u,3u,7u,10u,96u,200u}) for(uint inverse:{1u,7u,64u}) {
    const uint fft=decimation*inverse;
    for(uint offset=1;offset<=decimation;++offset) for(uint k=0;k<inverse;++k) {
      uint phase=k*offset,step=(offset%decimation)*inverse;
      for(uint r=0;r<decimation;++r) {
        const uint expected=uint((uint64_t(k)+uint64_t(r)*inverse)*offset%fft);
        assert(phase==expected && phase<fft);
        const auto turn=std::complex<float>(blah2::channelizer::mixerTurn(phase,-1,fft));
        const auto direct=std::polar(1.,2*std::acos(-1.)*double(expected)/fft);
        assert(std::abs(std::complex<double>(turn)-direct)<1e-7);
        if(!phase)assert(turn==std::complex<float>(1,0));
        phase=foldPhaseAdvance(phase,step,fft);
      }
    }
  }
  const uint maximum=std::numeric_limits<uint>::max();
  for(uint fft:{maximum,maximum-1,maximum/2+1})
    for(uint phase:{0u,1u,fft/2,fft-1}) for(uint step:{0u,1u,fft/2,fft-1})
      assert(foldPhaseAdvance(phase,step,fft)==(uint64_t(phase)+step)%fft);
}
'''
        with tempfile.TemporaryDirectory(prefix="vectorwarp-fold-phase-") as directory:
            executable = str(pathlib.Path(directory) / "test")
            subprocess.run([shutil.which("c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-I", str(ROOT / "src"), "-x", "c++", "-", "-o", executable],
                           input=fixture, text=True, check=True, capture_output=True, timeout=30)
            subprocess.run([executable], check=True, capture_output=True, timeout=5)

    @unittest.skipUnless(shutil.which("c++"), "C++ compiler required for startup policy")
    def test_offline_cold_start_retains_only_bounded_transport_allowance(self):
        fixture = r'''
#include "process/ambiguity/GpuProcess.h"
#include <cassert>
#include <limits>
int main() {
  using namespace blah2;
  for (double cpi : {20., 100., 500., 2000.}) {
    assert(gpuStartupDeadlineMs(cpi,30000,false)==gpuCpiStartupDeadlineMs(cpi,30000));
    assert(gpuStartupDeadlineMs(cpi,30000,true)==30000);
    assert(gpuStartupDeadlineMs(cpi,7000,true)==7000);
    assert(gpuStartupDeadlineMs(cpi,30000,false,true)==30000);
    assert(gpuStartupDeadlineMs(cpi,30000,true,true)==30000);
  }
  for (bool offline : {false,true}) for (bool required : {false,true}) {
    for (double cpi : {0.,-1.,std::numeric_limits<double>::infinity(),
                       std::numeric_limits<double>::quiet_NaN()}) {
      try { gpuStartupDeadlineMs(cpi,30000,offline,required); assert(false); }
      catch (const std::invalid_argument&) {}
    }
    try { gpuStartupDeadlineMs(20,0,offline,required); assert(false); }
    catch (const std::invalid_argument&) {}
  }
  assert(gpuCpiFrameDeadlineMs(20,5000)==500);
  assert(gpuCpiFrameDeadlineMs(500,5000)==1500);
  assert(GpuProcessOptions{}.startupMs==30000 && GpuProcessOptions{}.frameMs==5000);
}
'''
        with tempfile.TemporaryDirectory(prefix="vectorwarp-startup-policy-") as directory:
            executable = str(pathlib.Path(directory) / "test")
            subprocess.run([shutil.which("c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-I", str(ROOT / "src"), "-x", "c++", "-", "-o", executable],
                           input=fixture, text=True, check=True, capture_output=True, timeout=30)
            subprocess.run([executable], check=True, capture_output=True, timeout=5)

    def test_every_gpu_route_binds_startup_policy_to_explicit_replay_state(self):
        lane = "".join((ROOT / "src/process/pipeline/CanonicalRadar.cpp").read_text().split())
        main = "".join((ROOT / "src/blah2.cpp").read_text().split())
        for call in (
            "gpuStartupDeadlineMs(config.cpiSeconds*1000.0,options.startupMs,config.offlineReplay,residentRequired)",
            "gpuStartupDeadlineMs(cpiSeconds*1000.0,options.startupMs,offline)",
            "gpuStartupDeadlineMs(config.cpiSeconds*1000.0,options.startupMs,config.offlineReplay)",
        ):
            self.assertIn(call, lane)
        self.assertIn("gpuStartupDeadlineMs(tCpi*1000.0,multiGpuOptions.startupMs,state)", main)
        for source in (lane, main):
            self.assertNotIn("gpuCpiStartupDeadlineMs(", source)
            self.assertNotIn("gpuResidentStartupDeadlineMs(", source)
        self.assertEqual(lane.count("gpuStartupDeadlineMs("), 4)
        self.assertEqual(main.count("gpuStartupDeadlineMs("), 1)
        self.assertIn("if(!offline)options.frameMs=gpuCpiFrameDeadlineMs(", lane)
        self.assertEqual(lane.count("if(!config.offlineReplay)options.frameMs=gpuCpiFrameDeadlineMs("), 3)
        self.assertIn("if(!state)multiGpuOptions.frameMs=blah2::gpuCpiFrameDeadlineMs(", main)

    def test_temporary_file_callers_declare_linux_and_darwin_functions_directly(self):
        callers = []
        for directory in ("src", "core", "test", "bench"):
            for path in (ROOT / directory).rglob("*"):
                if path.suffix not in (".c", ".cc", ".cpp", ".h", ".hpp"):
                    continue
                source = path.read_text()
                if not re.search(r"\b(?:mkdtemp|mkstemp|mkstemps|mkostemp|mkostemps)\s*\(", source):
                    continue
                callers.append(path.relative_to(ROOT))
                with self.subTest(source=callers[-1]):
                    self.assertRegex(source, r"(?m)^\s*#\s*include\s*<(?:cstdlib|stdlib\.h)>")
                    self.assertRegex(source, r"(?m)^\s*#\s*include\s*<unistd\.h>")
        self.assertIn(pathlib.Path("test/json/TestJsonOutput.cpp"), callers)

    @unittest.skipUnless(shutil.which("clang++"), "Clang required for strict declaration check")
    def test_temporary_file_headers_compile_under_strict_cpp17(self):
        source = """#include <cstdlib>
#include <unistd.h>
void declarations(char* pattern) { (void)::mkdtemp(pattern); (void)::mkstemp(pattern); }
"""
        result = subprocess.run([shutil.which("clang++"), "-std=c++17", "-Wall", "-Werror",
                                 "-fsyntax-only", "-x", "c++", "-"], input=source, text=True,
                                capture_output=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stderr)

    @unittest.skipUnless(shutil.which("clang++"), "Clang required for private-field diagnostics")
    def test_submit_context_probe_compiles_and_refuses_unsupported_platform(self):
        prelude = r'''
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <stdexcept>
#include <string>
#if defined(__linux__)
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
'''
        fixture = r'''
#include "core/GpuSubmitContextProbe.private.h"
int main() {
#if defined(__linux__)
  static_assert(SubmitContextProbe::supported());
#else
  static_assert(!SubmitContextProbe::supported());
  SubmitContextProbe probe(nullptr);
  auto record = probe.start(); record.after = probe.take();
  if (record.supported || record.schedulerEnabled != -1 ||
      record.before.schedulerError != ENOSYS || record.before.processError != ENOSYS ||
      record.before.cgroupError != ENOSYS) return 1;
  std::ostringstream output; SubmitContextProbe::write(output, 0, 0, record);
  for (const char* field : {"supported=0", "scheduler_valid=0", "process_valid=0",
                            "cgroup_valid=0", "own_membership_verified=0"})
    if (output.str().find(field) == std::string::npos) return 2;
#endif
}
'''
        with tempfile.TemporaryDirectory(prefix="vectorwarp-submit-context-") as directory:
            executable = str(pathlib.Path(directory) / "probe")
            for platform in ("native", "unsupported"):
                with self.subTest(platform=platform):
                    source = prelude + ("\n#undef __linux__\n" if platform == "unsupported" else "") + fixture
                    result = subprocess.run([shutil.which("clang++"), "-std=c++17", "-Wall", "-Werror",
                                             "-Wunused-private-field", "-I", str(ROOT), "-x", "c++", "-",
                                             "-o", executable], input=source, text=True,
                                            capture_output=True, timeout=15)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    subprocess.run([executable], check=True, capture_output=True, timeout=5)

    def test_replay_qualification_declares_its_darwin_entropy_primitive(self):
        source = (ROOT / "src/process/ambiguity/ReplayGpuQualification.h").read_text()
        self.assertRegex(source, r"#ifdef __APPLE__\s+#include <sys/random.h>\s+#endif")
        self.assertLess(source.index("#include <sys/random.h>"), source.index("getentropy("))
        self.assertIn("getentropy(&s.control.nonce,sizeof(s.control.nonce))||!s.control.nonce", source)
        self.assertIn("#include <unistd.h>", source)  # Linux declaration remains self-contained.

    def test_driver_query_close_threshold_is_only_declared_for_consuming_platforms(self):
        source = (ROOT / "src/process/ambiguity/GpuProcess.cpp").read_text()
        self.assertRegex(source, r"#ifndef __APPLE__\s+const int closeFrom="
                                r"gpu_artifact_binding::active\(\)\?7:3;\s+#endif")
        self.assertEqual(source.count("const int closeFrom="), 1)
        self.assertIn("posix_spawn_file_actions_addclosefrom_np(&actions, closeFrom)", source)
        self.assertIn("if (fd >= closeFrom) posix_spawn_file_actions_addclose(&actions, fd)", source)
        self.assertIn("posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT)", source)

    def test_darwin_gpu_spawns_omit_addclose_on_sparse_descriptors_and_report_errno(self):
        gpu_process = (ROOT / "src/process/ambiguity/GpuProcess.cpp").read_text()
        self.assertIn("output = fcntl(descriptors[0], F_DUPFD_CLOEXEC, 10);", gpu_process)
        self.assertIn("childOutput = fcntl(descriptors[1], F_DUPFD_CLOEXEC, 10);", gpu_process)
        self.assertRegex(
            gpu_process,
            r"#ifndef __APPLE__\s+if\(gpu_artifact_binding::active\(\)\)for\(int fd=3;fd<6;\+\+fd\)\s+"
            r"if\(posix_spawn_file_actions_addclose\(&actions,fd\)\)",
        )
        self.assertIn("spawnFailureDetail(error)", gpu_process)

        binding = (ROOT / "src/process/ambiguity/GpuArtifactBinding.h").read_text()
        self.assertRegex(
            binding,
            r"#ifndef __APPLE__\s+\|\|\(!qualification&&posix_spawn_file_actions_addclose\(&actions,5\)\)\s+#endif",
        )
        transport = (ROOT / "src/process/ambiguity/GpuWorkerTransport.private.h").read_text()
        self.assertIn("posix_spawn errno ", transport)
        wideband = (ROOT / "src/process/ambiguity/GpuWidebandProcess.cpp").read_text()
        self.assertIn("posix_spawn errno ", wideband)

    def test_vulkan_resources_are_shared_but_backend_policy_stays_local(self):
        ambiguity = ROOT / "src/process/ambiguity"
        shared = (ambiguity / "VulkanResources.private.h").read_text()
        for marker in ("struct Buffer", "struct Kernel", "struct NativePlan", "multiplySource", "chirpPrepareSource"):
            self.assertTrue(marker in shared, f"canonical resource missing: {marker}")
        for path, action in ((ambiguity / "VulkanBackend.cpp", "using CPU"),
                             (ROOT / "core/VulkanBackend.private.cpp", "resident route stopped")):
            source = path.read_text()
            self.assertTrue('VulkanResources.private.h"' in source)
            self.assertTrue(f'memoryFailureAction = "{action}"' in source)
            for marker in ("struct Buffer", "struct Kernel", "struct NativePlan", "multiplySource =", "chirpPrepareSource ="):
                self.assertFalse(marker in source, f"duplicate resource returned: {marker}")
            for marker in ("struct Instance", "struct Context", "budgetAllocateMemory"):
                self.assertTrue(marker in source, f"backend policy moved: {marker}")

    def test_portable_factory_has_one_owner_and_advanced_modules_keep_identity(self):
        ambiguity = ROOT / "src/process/ambiguity"
        portable = (ambiguity / "VulkanBackend.cpp").read_text()
        private = (ROOT / "core/VulkanBackend.private.cpp").read_text()
        for marker in ("class VulkanBackend final", "blah2_gpu_create("):
            self.assertTrue(marker in portable, f"portable owner missing {marker}")
            self.assertFalse(marker in private, f"duplicate portable implementation: {marker}")
        for marker in ("blah2_gpu_driver_status", "blah2_gpu_devices"):
            self.assertTrue(marker in private, f"advanced module identity missing {marker}")
        worker = (ambiguity / "GpuWorker.cpp").read_text()
        for factory in ("blah2_gpu_create", "blah2_gpu_create_resident", "blah2_gpu_create_wideband"):
            self.assertTrue(f'"{factory}"' in worker, f"worker factory missing {factory}")

    def test_resident_private_pipeline_only_accepts_captured_reference(self):
        pipeline = (ROOT / "core/GpuResidentFrame.private.h").read_text()
        reference = (ROOT / "core/GpuReferenceSpectrum.private.h").read_text()
        for marker in ("ReferenceMode::supplied", "residentSuppliedReference",
                       "bool prepareReference(", "bool finishRadar(", "probePositiveLog"):
            self.assertFalse(marker in pipeline, f"unreachable private route returned: {marker}")
        self.assertIn("capturedArray=1, capturedDedicated=2", reference)
        self.assertTrue("GPU_RESIDENT_UNSUPPORTED reference mode" in pipeline)
        self.assertTrue("supplied_reference=0" in pipeline)  # Stable qualification field.
        self.assertFalse("positive-log-probe" in reference)

    def test_ready_reply_drain_and_resident_control_deadlines(self):
        ambiguity = ROOT / "src/process/ambiguity"
        policy = (ambiguity / "GpuWorkerLifetime.h").read_text()
        self.assertLess(policy.index("const int ready=poll"), policy.index("if(now>=deadline)"))
        self.assertIn("std::max<int64_t>(0", policy)
        wideband = (ambiguity / "GpuWidebandProcess.cpp").read_text()
        resident = (ambiguity / "GpuResidentProcess.cpp").read_text()
        self.assertIn("gpu_receive_deadline::waitReadableDetailed(fd,deadline)", wideband)
        self.assertIn("gpu_receive_deadline::waitReadable(fd,deadline", resident)
        for source in (wideband, resident):
            self.assertIn("MSG_DONTWAIT", source)
        self.assertIn("r=reply(pendingBegin_+std::chrono::milliseconds(options_.frameMs),", wideband)
        self.assertIn("const auto ready=reply(startupDeadline,", wideband)
        self.assertNotIn("1-ms floor", wideband)
        for operation in ("commit", "abort", "published", "restore", "resetInput"):
            start = resident.index(f"auto p=request(Op::{operation})")
            send = resident.index("transport::sendPacket(child_->fd(),p)", start)
            self.assertIn("deadline_=Clock::now()+std::chrono::milliseconds", resident[start:send])
        fixture = (ROOT / "test/gpu/TestGpuResidentProcess.cpp").read_text()
        for marker in ("Queued resident reply rejected after deadline", "Delayed control acknowledgments", '"commit-timeout"', '"published-timeout"'):
            self.assertIn(marker, fixture)

    def test_live_frame_diagnostics_are_inert_and_offline_output_is_deferred(self):
        ambiguity = ROOT / "src/process/ambiguity"
        policy = (ambiguity / "GpuWorkerLifetime.h").read_text()
        self.assertIn("appendEnvironment", policy)
        self.assertIn("environment.erase", policy)
        self.assertIn("gpu_worker_lifetime::expectedParent()!=getppid()", policy)
        self.assertIn("offline?parseLimit", policy)
        for filename in ("GpuWorkerTransport.private.h", "GpuWidebandProcess.cpp"):
            source = (ambiguity / filename).read_text()
            self.assertIn("gpu_offline_diagnostics::appendEnvironment(childEnvironment,options_.offlineTransportTrace)", source)
        profile = (ambiguity / "GpuClutterProfile.h").read_text()
        self.assertNotIn("std::cerr", profile)
        self.assertNotIn("std::getenv", profile)
        self.assertIn("gpu_offline_diagnostics::frameLimit()", profile)
        deferred = (ambiguity / "GpuDeferredDiagnostics.h").read_text()
        self.assertIn("void flush()noexcept{active_=false;}", deferred)
        self.assertIn("deferredOutput().append", deferred)
        self.assertIn("maximumBytes=64*65536", deferred)
        self.assertNotIn("active_?stream_:std::cerr", deferred)
        self.assertIn("context_.diagnostics.stream()<<std::setprecision(12)<<\"GPU_TRACKER_COMMIT", (ROOT / "core/GpuTracker.private.h").read_text())
        fixture = (ROOT / "test/gpu/TestFrameDiagnostics.cpp").read_text()
        self.assertIn("Blocked stderr delayed reply/object destruction", fixture)

    def test_wideband_generic_fp32_admission_is_not_a_sample_rate_policy(self):
        root = ROOT / "src/process/ambiguity"
        planner = (root / "GpuWidebandChannelizer.cpp").read_text()
        module = (root / "GpuWidebandModule.cpp").read_text() + "\n" + (ROOT / "core/GpuWidebandStage.private.h").read_text()
        self.assertNotIn("2400000", planner)
        self.assertNotIn("2400000", module)
        self.assertIn("Context::Arithmetic::fp32", module)
        self.assertIn("maxStorageBufferRange", module)
        self.assertIn("layout_.totalBytes > (512ULL << 20)", planner)
        self.assertIn("VW_SECOND_OUTPUT_RATE", (ROOT / "test/gpu/TestGpuWidebandPhysical.cpp").read_text())

    def test_wideband_trace_policy_change_has_a_new_private_wire_version(self):
        transport = (ROOT / "src/process/ambiguity/GpuWidebandProcess.cpp").read_text()
        self.assertIn("constexpr uint32_t magic=0x42574703", transport)
        self.assertNotIn("0x42574701", transport)
        self.assertNotIn("0x42574702", transport)
        fixture = (ROOT / "test/unit/process/ambiguity/TestGpuWidebandProcess.cpp").read_text()
        self.assertIn('"legacy-header"', fixture)
        self.assertIn('"legacy-reply"', fixture)

    def test_all_worker_routes_bind_the_spawning_parent_without_rejecting_pid_one(self):
        root = ROOT / "src/process/ambiguity"
        for name in ("GpuWorkerTransport.private.h", "GpuWidebandProcess.cpp"):
            source = (root / name).read_text()
            self.assertIn("gpu_worker_lifetime::bindParent(childEnvironment)", source, name)
        for name in ("GpuProcess.cpp", "GpuResidentProcess.cpp", "GpuWidebandProcess.cpp"):
            source = (root / name).read_text()
            self.assertIn("gpu_worker_lifetime::protectWorker()", source, name)
            self.assertNotRegex(source, r"parent\s*==\s*1", name)
        for name, policy in (("GpuProcess.cpp", "portable"), ("GpuResidentProcess.cpp", "resident")):
            source = (root / name).read_text()
            self.assertIn('#include "GpuWorkerTransport.private.h"', source)
            self.assertIn("std::make_unique<gpu_worker_transport::Child>", source)
            self.assertIn("gpu_worker_transport::" + policy, source)
        self.assertFalse((root / "GpuResidentTransport.private.h").exists())
        helper = (root / "GpuWorkerLifetime.h").read_text()
        self.assertIn("getppid() != parent", helper)
        self.assertIn("PR_SET_PDEATHSIG", helper)
        self.assertIn("EVFILT_PROC", helper)
        tests = (ROOT / "cmake/GpuProcessTests.cmake").read_text()
        self.assertIn("NAME gpuWorkerLifetime", tests)
        self.assertIn("NAME gpuWorkerPidNamespace", tests)

    def test_retired_alternate_processor_sources_and_build_routes_are_absent(self):
        for path in ("src/process/mixed", "test/unit/process/mixed"):
            self.assertFalse(any(item.is_file() for item in (ROOT / path).rglob("*")), path)
        for path in ("CMakeLists.txt", "cmake/GpuAcceleration.cmake", "bench/Pipeline.cpp",
                     "src/blah2.cpp", "src/process/clutter/WienerHopf.cpp",
                     "src/process/ambiguity/Ambiguity.cpp", "src/process/ambiguity/Ambiguity.h"):
            source = (ROOT / path).read_text()
            for token in ("VECTORWARP_MIXED_AUTO", "process/mixed/", "blah2::mixed",
                          "testMixed", "mixedAutoPolicy", "mixedWorkerFaults",
                          "VECTORWARP_MIXED_FIR_BENCH", "VECTORWARP_GPU_BLOCKED_FULL_BENCH",
                          "VECTORWARP_GPU_PARTIAL_AMBIGUITY_BENCH"):
                self.assertNotIn(token, source, f"{path}: retired alternate processor {token}")
        source = (ROOT / "test/unit/process/ambiguity/TestAccelerationFallback.cpp").read_text()
        for fault in ('"nan-tail"', '"wrong-tail"'):
            self.assertIn(fault, source, "Retired full-map tail guards must live on the canonical path")

    def test_production_has_no_pi_specific_frozen_dsp_pipeline(self):
        processor = (ROOT / "src/blah2.cpp").read_text()
        canonical = (ROOT / "src/process/pipeline/CanonicalRadar.cpp").read_text()
        cmake = (ROOT / "cmake/GpuAcceleration.cmake").read_text()
        bench_cmake = (ROOT / "bench/CMakeLists.txt").read_text()
        for source in (processor, canonical, cmake, bench_cmake):
            for token in ("VECTORWARP_MIXED_AUTO", "pi4Host", "blah2MixedWorker",
                          "process/mixed/", "mixed::"):
                self.assertNotIn(token, source)
        self.assertIn("std::make_unique<Acceleration>(", canonical)
        pipeline = (ROOT / "src/process/pipeline/RadarPipeline.h").read_text()
        self.assertIn("pipeline::processFrontend(", canonical)
        self.assertTrue("acceleration->processClutter(" in pipeline)
        self.assertTrue("acceleration->process(" in pipeline)
        for path in ("script/build-native.sh", "script/package-native.sh", "script/install-native.sh"):
            source = (ROOT / path).read_text()
            self.assertIn(' validate ', source)
            self.assertIn('artifact-plan.py', source)
        for path in ("script/build-macos.sh", "packaging/pi/verify-pi4-image.sh"):
            source = (ROOT / path).read_text()
            self.assertIn("historical mixed DSP workers are not part of the unified", source)
            refusal = next(line for line in source.splitlines()
                           if "[[ ! -e $" in line and "/bin/blah2-mixed-worker" in line)
            self.assertIn("&& ! -L $", refusal)
        image = (ROOT / "packaging/pi/verify-pi4-image.sh").read_text()
        required_workers = next(line for line in image.splitlines()
                                if "required_elfs=" in line)
        self.assertNotIn("mixed", required_workers)
        for path in ("docs/MACOS.md", "docs/SDRPLAY_SETUP.md"):
            source = (ROOT / path).read_text()
            for receiver in ("cpu", "usrp", "hackrf", "rspduo", "kraken"):
                self.assertNotIn(f"--backend {receiver}", source)

    def test_runtime_gpu_receipts_use_exact_device_identity(self):
        portable = (ROOT / "src/process/ambiguity/Acceleration.cpp").read_text()
        wideband = (ROOT / "src/process/ambiguity/GpuWidebandModule.cpp").read_text() + "\n" + (ROOT / "core/GpuWidebandStage.private.h").read_text()
        self.assertIn("status_.device = gpu_->device().id", portable)
        self.assertIn("deviceName()const override{return context_.candidate.info.id;}", wideband)
        self.assertIn('status_.gpuExecutionBackend = "vulkan"', portable)
        self.assertIn('clutterStatus_.gpuExecutionBackend = "vulkan"', portable)

    def test_portable_lane_transport_uses_exact_mapping_and_private_allocation_limit(self):
        transport = (ROOT / "src/process/ambiguity/GpuProcess.cpp").read_text()
        self.assertIn("uint64_t gpuProcessMappingBytes(const GpuGeometry& geometry)", transport)
        self.assertIn("const uint64_t bytes = Layout(geometry).bytes", transport)
        self.assertIn("bytes > UINT64_MAX - (uint64_t(page) - 1)", transport)
        self.assertIn("((bytes + uint64_t(page) - 1) / uint64_t(page)) * uint64_t(page)", transport)
        shared = (ROOT / "src/process/ambiguity/GpuWorkerTransport.private.h").read_text()
        self.assertIn("if (options_.allocationLimitBytes)", shared)
        self.assertIn('rfind("BLAH2_GPU_ALLOCATION_LIMIT_BYTES=", 0)', shared)
        self.assertIn("argv, childEnvironmentPointers.data()", shared)
        self.assertNotIn('setenv("BLAH2_GPU_ALLOCATION_LIMIT_BYTES"', shared)
        fixture = (ROOT / "test/gpu/TestGpuProcess.cpp").read_text()
        self.assertIn("Portable mapping reservation lost physical page rounding", fixture)
        self.assertIn("Lane construction mutated the parent's environment", fixture)

    def test_auto_uses_correctness_and_health_not_comparative_speed(self):
        acceleration = (ROOT / "src/process/ambiguity/Acceleration.cpp").read_text()
        wideband = (ROOT / "src/process/ambiguity/GpuWidebandFallback.h").read_text()
        for source in (acceleration, wideband):
            self.assertNotIn(".95", source)
            self.assertNotIn("CPU is faster", source)
            self.assertNotIn("CPU clutter is faster", source)
            self.assertNotIn("slowWindows_", source)
        for metric in ("status_.cpuMs = median(cpuTimes_)",
                       "status_.gpuMs = median(gpuTimes_)",
                       "clutterStatus_.cpuMs = median(clutterCpuTimes_)",
                       "clutterStatus_.gpuMs = median(clutterGpuTimes_)"):
            self.assertIn(metric, acceleration)
        self.assertIn("GPU clutter accuracy check failed", acceleration)
        self.assertNotIn("gpuMilliseconds>deadlineMilliseconds", wideband)
        self.assertIn("!std::isfinite(gpuMilliseconds)", wideband)
        self.assertNotIn("cpuMilliseconds", wideband)
        # Clutter/FIR composition and ambiguity use the same admission class.
        fixture = (ROOT / "test/unit/process/ambiguity/TestAccelerationFallback.cpp").read_text()
        self.assertIn("Slower-but-correct GPU timing evidence", fixture)
        self.assertIn("AUTO rejected slower-but-correct GPU clutter or ambiguity", fixture)

    @unittest.skipUnless(shutil.which("cmake"), "CMake is required")
    def test_standalone_gpu_project_resolves_shared_socket_dependencies(self):
        with tempfile.TemporaryDirectory(prefix="vectorwarp-gpu-standalone-") as temp:
            result = subprocess.run([
                "cmake", "-S", str(ROOT / "test/gpu"), "-B", temp,
                "-DBLAH2_GPU=OFF", "-DBUILD_TESTING=ON"],
                capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_native_targets_and_capabilities_are_receiver_independent(self):
        cmake = (ROOT / "cmake/GpuAcceleration.cmake").read_text()
        conditions = []
        guarded_targets = set()
        for line in cmake.splitlines():
            line = line.strip()
            if line.startswith("if("):
                conditions.append(line)
            elif line.startswith("endif("):
                conditions.pop()
            for target in ("blah2GpuResidentVulkan", "blah2GpuWidebandVulkan"):
                if line.startswith(f"add_library({target} "):
                    guarded_targets.add(target)
                    expected = ("if(BLAH2_GPU_RESIDENT_ELIGIBLE)" if
                                target == "blah2GpuResidentVulkan" else
                                "if(BLAH2_GPU_WIDEBAND_ELIGIBLE)")
                    self.assertIn(expected, conditions)
                    self.assertFalse(any("KRAKEN" in item or "RECEIVER" in item
                                         or "ENABLE_USRP" in item or "ENABLE_RSPDUO" in item
                                         or "ENABLE_HACKRF" in item for item in conditions))
        self.assertEqual(guarded_targets, {"blah2GpuResidentVulkan", "blah2GpuWidebandVulkan"})
        for feature in ("RESIDENT", "WIDEBAND"):
            for target in ("blah2", "blah2GpuWorker"):
                self.assertIn(
                    f"target_compile_definitions({target} PRIVATE VECTORWARP_{feature}_GPU=1)",
                    cmake,
                )
        self.assertIn('OR BLAH2_GPU_ADVANCED STREQUAL "ON"', cmake)
        self.assertIn("GPU build capabilities:", cmake)

    def test_fp32_wideband_does_not_require_shader_float64(self):
        context = (ROOT / "core/VulkanBackend.private.cpp").read_text()
        wideband = (ROOT / "src/process/ambiguity/GpuWidebandModule.cpp").read_text() + "\n" + (ROOT / "core/GpuWidebandStage.private.h").read_text()
        self.assertIn("Arithmetic { fp32, fp64 }", context)
        self.assertIn("arithmetic == Arithmetic::fp64 && !supported.shaderFloat64", context)
        self.assertIn("Context::Arithmetic::fp32", wideband)
        self.assertIn("VECTORWARP_GPU_FP32_MODULE", wideband)

    def test_wideband_transport_enforces_worker_descriptor_isolation(self):
        source = (ROOT / "src/process/ambiguity/GpuWidebandProcess.cpp").read_text()
        self.assertIn("POSIX_SPAWN_CLOEXEC_DEFAULT", source)
        self.assertIn("posix_spawn_file_actions_addinherit_np(&actions,fd)", source)
        self.assertIn("posix_spawn_file_actions_addclosefrom_np(&actions,gpu_artifact_binding::active()?7:5)", source)
        self.assertIn("gpu_artifact_binding::spawnActions(actions,false)", source)
        self.assertNotIn("mkstemp(", source)
        self.assertIn("shm_open(name,O_RDWR|O_CREAT|O_EXCL,0600)", source)
        self.assertIn("shm_unlink(name)", source)
        self.assertIn("sysconf(_SC_PAGESIZE)", source)
        self.assertIn("close(4);", source)
        self.assertIn('opendir("/proc/self/fd")', source)
        self.assertLess(source.index("const bool standardOpen"), source.index("shm_open("))
        self.assertLess(source.index("const bool standardOpen"), source.index("memory_=int(syscall"))
        self.assertIn("if(attributesReady)posix_spawnattr_destroy", source)
        fixture = (ROOT / "test/unit/process/ambiguity/TestGpuWidebandProcess.cpp").read_text()
        self.assertIn("F_DUPFD,100", fixture)
        self.assertIn("VW_MOCK_WIDEBAND_CLOSED_STD", fixture)

    def test_worker_dispatch_checks_compiled_modules_not_host_os(self):
        worker = (ROOT / "src/process/ambiguity/GpuWorker.cpp").read_text()
        self.assertIn("#ifdef VECTORWARP_RESIDENT_GPU", worker)
        self.assertIn("#ifdef VECTORWARP_WIDEBAND_GPU", worker)
        self.assertNotIn("#ifdef __linux__", worker)
        native = (ROOT / "core/VulkanBackend.private.cpp").read_text()
        self.assertIn('#if !defined(__linux__) && !defined(__APPLE__) && !defined(VECTORWARP_GPU_FP32_MODULE)', native)

    def test_policy_runs_on_linux_and_both_macos_release_architectures(self):
        command = "python3 test/packaging/test_gpu_platform_contract.py -v"
        for workflow in ("ci.yml", "macos.yml"):
            source = (ROOT / ".github/workflows" / workflow).read_text()
            self.assertIn(command, source, workflow)
        release = (ROOT / ".github/workflows/release-packages.yml").read_text()
        self.assertNotIn(command, release)
        self.assertIn(
            'script/verify-release-ci.py --source-sha "$GITHUB_SHA"', release
        )
        macos = (ROOT / ".github/workflows/macos.yml").read_text()
        self.assertIn("macos-15", macos)
        self.assertNotIn("macos-15-intel", macos)

    def test_physical_receipts_are_required_and_self_hosted_work_is_trusted(self):
        qualification = (ROOT / ".github/workflows/gpu-qualification.yml").read_text()
        self.assertIn("workflow_dispatch:", qualification)
        self.assertNotIn("  pull_request:", qualification)
        self.assertNotIn("  push:", qualification)
        self.assertIn("report.get('protected') is not True", qualification)
        self.assertIn("report['commit']['sha'] != os.environ['GITHUB_SHA']", qualification)
        for feature in ("FP32", "FP64"):
            self.assertIn(f"vars.VECTORWARP_GPU_{feature}_RUNNER_LABELS", qualification)
        self.assertIn("--backend all --gpu on", qualification)
        self.assertIn("max-parallel: 2", qualification)
        self.assertIn("--source-sha", qualification)
        gate = (ROOT / ".github/workflows/gpu-receipt-gate.yml").read_text()
        self.assertIn("script/verify-release-ci.py", gate)
        self.assertIn("gate['collect'](sha, workflows=('gpu-qualification.yml',))", gate)
        self.assertNotIn("'--status', 'success'", gate)
        self.assertIn("verify_qualification_receipts.py", gate)
        release = (ROOT / ".github/workflows/release-packages.yml").read_text()
        self.assertIn("needs: [validate, qualified-linux-gpu]", release)
        for name in ("macos.yml", "macos-standalone.yml"):
            source = (ROOT / ".github/workflows" / name).read_text()
            self.assertIn("test/macos/standalone_driver_probe.py", source)
            self.assertNotIn("test/gpu/product_parity_test.py", source)
            self.assertNotIn("macos-15-intel", source)


if __name__ == "__main__":
    unittest.main()
