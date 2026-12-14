"""No-build wiring and independent coordinate tests; not GPU qualification."""
import math
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def offset(scale, newest, older, age):
    mean = .5 * newest + .5 * older
    rate = scale * mean
    displacement = rate * age
    fixed = math.floor(abs(displacement) * 65536 + .5)
    nearest = (fixed + 32768) // 65536
    return -nearest if displacement < 0 else nearest


class GpuEfficiencyContract(unittest.TestCase):
    @unittest.skipUnless(shutil.which("c++"), "C++ compiler required for the bounded VkFFT mock")
    def test_shared_fft_plan_precision_binding_and_failure_cleanup(self):
        source = (ROOT / "src/process/ambiguity/VulkanResources.private.h").read_text()
        plan = "struct NativePlan {" + source.split("struct NativePlan {", 1)[1].split(
            "\n};", 1)[0] + "\n};\n"
        fixture = r'''
#include <cassert>
#include <cstdint>
#include <stdexcept>
#include <string>
#define VKFFT_BACKEND 0
using VkDevice = uint64_t;
using VkCommandBuffer = uint64_t;
using VkFFTResult = int;
constexpr int VKFFT_SUCCESS = 0;
struct VkFFTSpecializationConstantsLayout {
  int LUT = 0, LUT_4step = 0, normalize = 0, numStages = 1;
  uint64_t stageRadix[33]{4};
};
struct VkFFTAxis { VkFFTSpecializationConstantsLayout specializationConstants{}; };
struct VkFFTPlan {
  uint64_t numAxisUploads[3]{1, 0, 0};
  uint64_t axisSplit[3][4]{{1}};
  VkFFTAxis axes[3][4]{};
};
struct VkFFTConfiguration {
  uint64_t FFTdim = 0, size[3]{}, numberBatches = 0, doublePrecision = 0, normalize = 0, useLUT = 0;
  uint64_t useLUT_4step = 0, allocateTempBuffer = 0;
  uint64_t *device = nullptr, *queue = nullptr, *fence = nullptr, *commandPool = nullptr;
  uint64_t *physicalDevice = nullptr, *bufferSize = nullptr, *buffer = nullptr;
  uint64_t *inputBufferSize = nullptr;
  uint64_t omitDimension[3]{}, inputBufferStride[3]{}, bufferStride[3]{}, groupedBatch[3]{};
  uint64_t performZeropadding[3]{}, fft_zeropad_left[3]{}, fft_zeropad_right[3]{};
  int isCompilerInitialized = 0, makeForwardPlanOnly = 0;
  int isInputFormatted = 0, specifyOffsetsAtLaunch = 0;
};
struct VkFFTApplication {
  VkFFTConfiguration configuration{};
  int useBluesteinFFT[3]{};
  VkFFTPlan* localFFTPlan = nullptr;
  VkFFTPlan* localFFTPlan_inverse = nullptr;
};
struct VkFFTLaunchParams {
  VkCommandBuffer* commandBuffer = nullptr;
  uint64_t *buffer = nullptr, *inputBuffer = nullptr, inputBufferOffset = 0;
};
struct Context { uint64_t device = 1, queue = 2, fence = 3, pool = 4;
  struct { uint64_t physical = 5; } candidate; };
struct Buffer { uint64_t bytes = 4096, handle = 6; };
VkFFTConfiguration captured;
VkFFTPlan mockPlanA{}, mockPlanB{};
int initResult = 0, appendResult = 0, releases = 0, appendedDirection = 0;
uint64_t appendedBuffer = 0, appendedCommand = 0;
uint64_t inputHandle = 0, inputOffset = 0;
int initializeVkFFT(VkFFTApplication* app, VkFFTConfiguration config) {
  captured = config;
  if (app) {
    app->configuration = config;
    app->localFFTPlan = &mockPlanA;
    app->localFFTPlan_inverse = config.makeForwardPlanOnly ? nullptr : &mockPlanA;
  }
  return initResult;
}
void deleteVkFFT(VkFFTApplication*) { ++releases; }
int VkFFTAppend(VkFFTApplication*, int direction, VkFFTLaunchParams* params) {
  inputHandle = params->inputBuffer ? *params->inputBuffer : 0;
  inputOffset = params->inputBufferOffset;
  appendedDirection = direction; appendedBuffer = *params->buffer;
  appendedCommand = *params->commandBuffer; return appendResult;
}
void startupTrace(const char*) {}
void checkFft(int result) { if (result) throw std::runtime_error("mock VkFFT failure"); }
'''
        checks = r'''
int main() {
  Context context; Buffer buffer;
  for (bool fp64 : {false, true}) for (bool lut : {false, true}) {
    NativePlan plan(context, buffer, 29, 3, lut, fp64);
    assert(captured.FFTdim == 1 && captured.size[0] == 29 && captured.numberBatches == 3);
    assert(captured.doublePrecision == fp64 && captured.useLUT == lut);
    assert(captured.device == &context.device && captured.queue == &context.queue);
    assert(captured.fence == &context.fence && captured.commandPool == &context.pool);
    assert(captured.physicalDevice == &context.candidate.physical);
    assert(captured.bufferSize == &buffer.bytes && captured.buffer == nullptr);
    assert(captured.isCompilerInitialized == 1);
    for (int direction : {-1, 1}) {
      ++buffer.handle; plan.append(17, direction);
      assert(appendedDirection == direction && appendedCommand == 17 && appendedBuffer == buffer.handle);
    }
  }
  assert(releases == 4);
  initResult = 4;
  try { NativePlan failed(context, buffer, 29, 3); assert(false); }
  catch (const std::runtime_error&) {}
  assert(releases == 5);
  initResult = 0; appendResult = 9;
  try { NativePlan failed(context, buffer, 29, 3); failed.append(17, -1); assert(false); }
  catch (const std::runtime_error&) {}
  assert(releases == 6);
  appendResult = 0;
  Buffer raw{2 * 4760 * 8, 41}, spectra{2 * 3 * 1280 * 8, 42};
  NativePlan::OverlapInput layout{&raw, 3, 2, 1160, 4760};
  {
    NativePlan forward(context, spectra, 1280, 6, false, false, 0, 0, 0, &layout);
    assert(captured.FFTdim == 2 && captured.size[0] == 1280 && captured.size[1] == 2);
    assert(captured.numberBatches == 3 && captured.makeForwardPlanOnly);
    assert(!captured.omitDimension[0] && captured.omitDimension[1]);
    assert(captured.inputBufferStride[0] == 4760 && captured.inputBufferStride[1] == 1160);
    assert(captured.bufferStride[0] == 3840 && captured.bufferStride[1] == 1280);
    assert(captured.inputBufferSize == &raw.bytes);
    assert(captured.isInputFormatted && captured.specifyOffsetsAtLaunch);
    forward.appendOverlap(19, 1);
    assert(appendedDirection == -1 && appendedCommand == 19 && inputOffset == 1160 * 8);
    assert(inputHandle == raw.handle && appendedBuffer == spectra.handle);
    forward.appendOverlap(19, 0);
    assert(inputOffset == 0);
    try { forward.appendOverlap(19, 2); assert(false); }
    catch (const std::invalid_argument&) {}
    try { forward.append(19, 1); assert(false); }
    catch (const std::logic_error&) {}
  }
  assert(releases == 7);
  --raw.bytes;
  try { NativePlan shortInput(context, spectra, 1280, 6, false, false, 0, 0, 0, &layout); assert(false); }
  catch (const std::invalid_argument&) {}
  {
    NativePlan base(context, buffer, 29, 3, false, false, 0, 0, 0, nullptr, false);
    NativePlan tail(context, buffer, 29, 2, false, false, 0, 0, 0, nullptr, true);
    NativePlan invPeer(context, buffer, 29, 2, false, false, 0, 0, 0, nullptr, false);
    assert(NativePlan::sameSchedule(base, tail));
    assert(!NativePlan::sameSchedule(base, tail, true));
    assert(NativePlan::sameSchedule(base, invPeer, true));
    tail.append(19, -1);
    try { tail.append(19, 1); assert(false); } catch (const std::logic_error&) {}
    mockPlanB = mockPlanA;
    mockPlanB.axes[0][0].specializationConstants.stageRadix[0] = 8;
    invPeer.app.localFFTPlan_inverse = &mockPlanB;
    assert(NativePlan::sameSchedule(base, invPeer, false));
    assert(!NativePlan::sameSchedule(base, invPeer, true));
    tail.app.localFFTPlan = &mockPlanB;
    assert(!NativePlan::sameSchedule(base, tail));
  }
}
'''
        with tempfile.TemporaryDirectory(prefix="vectorwarp-fft-plan-") as directory:
            executable = str(Path(directory) / "test")
            subprocess.run([shutil.which("c++"), "-std=c++17", "-x", "c++", "-", "-o", executable],
                           input=fixture + plan + checks, text=True, check=True,
                           capture_output=True, timeout=20)
            subprocess.run([executable], check=True, capture_output=True, timeout=5)

    def test_exact_coordinate_factorization(self):
        axes = list(range(-8, 9))
        cases = 0
        for scale in (0, -.566, -.5, math.nextafter(-.5, 0),
                      math.nextafter(-.5, -1), -32):
            for depth in (4, 8):
                for radius in (0, 4, 16):
                    table = [0] * (len(axes) * (2 * radius + 1) * depth)
                    for row in range(len(axes)):
                        for dr in range(-radius, radius + 1):
                            for age in range(depth):
                                rr = row - dr * age
                                at = (row * (2 * radius + 1) + dr + radius) * depth + age
                                if 0 <= rr < len(axes):
                                    table[at] = offset(scale, axes[row], axes[rr], age)
                                    for column in (0, 1, 32, 64):
                                        for dc in range(-2, 3):
                                            old = column - dc * age - offset(scale, axes[row], axes[rr], age)
                                            self.assertEqual(column - dc * age - table[at], old)
                                            cases += 1
        self.assertGreater(cases, 100000)

    def test_setup_uses_same_gpu_arithmetic_not_host_offsets(self):
        source = (ROOT / "core/GpuPostprocess.private.h").read_text()
        self.assertIn("if(p.a==3u)", source)
        self.assertIn("fractionalDelayOffset(readD(94u),row,uint(rr),age)", source)
        trajectory = source.split("if(p.a==1u)", 1)[1].split("return;", 1)[0]
        self.assertNotIn("fractionalDelayOffset(", trajectory)
        self.assertNotIn("readD(94u)", trajectory)
        self.assertIn("uint dpIdx=path/delayWidth;", trajectory)
        self.assertIn("uint offBase=offTable+(row*dopplerWidth+dpIdx)*ring;", trajectory)
        self.assertIn("m[offBase+age]", trajectory)
        constructor, append = source.split(" void append(VkCommandBuffer command,bool levelsFused=false,bool deferAdvance=false)", 1)
        self.assertIn("{offsetWords,3,0,0,0},tbdLocalSize_", constructor)
        self.assertNotIn("{offsetWords,3,0,0,0}", append)
        self.assertIn("maxStorageBufferRange", constructor)

    def test_tbd_uses_selected_portable_chunks_and_exact_dispatch_geometry(self):
        source = (ROOT / "core/GpuPostprocess.private.h").read_text()
        resources = (ROOT / "src/process/ambiguity/VulkanResources.private.h").read_text()
        self.assertIn("inline constexpr uint32_t tbdLocalSize=64u;", source)
        self.assertIn("return tbdLocalSize;", source)
        self.assertIn("shaderSources(config.replaySnapshot,tbdLocalSize_)", source)
        self.assertIn("kernels_[10]->append(command,{layout_.cells,0,0,0,0},tbdLocalSize_);", source)
        self.assertIn("kernels_[10]->append(command,{layout_.cells,1,0,0,0},tbdLocalSize_);", source)
        self.assertIn("kernels_[10]->append(command,{layout_.cells,2,0,0,0},tbdLocalSize_);", source)
        self.assertIn("append(VkCommandBuffer command, Push push, uint32_t workgroupSize=128u)", resources)
        self.assertIn("(push.count + workgroupSize - 1u) / workgroupSize", resources)
        parity = (ROOT / "test/gpu/TestGpuTbdFractional.cpp").read_text()
        self.assertIn('restoreGeometry("layout(local_size_x=64)","layout(local_size_x=32)",1);', parity)
        self.assertIn('restoreGeometry("#define TBD_LOCAL_SIZE 64u\\n","#define TBD_LOCAL_SIZE 32u\\n",1);', parity)
        self.assertIn("paths->append(command.command,{cells,1,0,0,0},localSize);", parity)

    @unittest.skipUnless(shutil.which("c++"), "C++ compiler required for the bounded dispatch mock")
    def test_tbd_selected_sizes_and_two_dimensional_dispatch(self):
        source = (ROOT / "core/GpuPostprocess.private.h").read_text()
        selector = "inline constexpr uint32_t tbdLocalSize=" + source.split(
            "inline constexpr uint32_t tbdLocalSize=", 1)[1].split("enum Counter", 1)[0]
        resources = (ROOT / "src/process/ambiguity/VulkanResources.private.h").read_text()
        method = "void append(VkCommandBuffer command, Push push, uint32_t workgroupSize=128u) {" + resources.split(
            "void append(VkCommandBuffer command, Push push, uint32_t workgroupSize=128u) {", 1)[1].split(
            "  template<class T>", 1)[0]
        fixture = r'''
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <stdexcept>
using VkCommandBuffer = uint64_t;
struct PostprocessConfig { uint32_t integrationDelayMotionBins=0, integrationDopplerMotionBins=0; };
struct Push { uint32_t count, a=0, b=0, c=0, d=0; };
constexpr int VK_PIPELINE_BIND_POINT_COMPUTE=0, VK_SHADER_STAGE_COMPUTE_BIT=0;
uint32_t dispatchX=0, dispatchY=0, dispatchZ=0;
void vkCmdBindPipeline(...) {}
void vkCmdBindDescriptorSets(...) {}
void vkCmdPushConstants(...) {}
void vkCmdDispatch(VkCommandBuffer, uint32_t x, uint32_t y, uint32_t z) {
 dispatchX=x; dispatchY=y; dispatchZ=z;
}
'''
        checks = r'''
int main() {
 Kernel kernel;
 for(uint32_t delay=0;delay<=2;++delay)for(uint32_t doppler=0;doppler<=16;++doppler){
  PostprocessConfig config{delay,doppler};
  assert(tbdWorkgroupSize(config)==64u);
 }
 for(uint32_t size:{32u,64u,128u})for(uint32_t groups:{1u,65534u,65535u,65536u,757861u}){
  // Counts on either side of a workgroup boundary, including dispatch row two.
  for(uint32_t count:{groups*size-1u,groups*size,groups*size+1u}){
   kernel.append(1,{count},size);
   const uint64_t needed=(uint64_t(count)+size-1)/size;
   assert(dispatchX==std::min<uint64_t>(needed,65535)&&dispatchZ==1);
   assert(dispatchY==(needed+dispatchX-1)/dispatchX&&dispatchY<=65535);
   for(uint32_t group:{0u,uint32_t(needed-1),dispatchX*dispatchY-1})for(uint32_t lane:{0u,size-1}){
    const uint32_t x=group%dispatchX,y=group/dispatchX;
    const uint64_t linear=uint64_t(x)*size+lane+uint64_t(y)*dispatchX*size;
    assert(linear==uint64_t(group)*size+lane);
   }
  }
 }
 for(uint32_t cells:{1u,32u,65u,65535u,65536u,757861u}){
  kernel.append(1,{128*cells});const auto oldX=dispatchX,oldY=dispatchY;
  for(uint32_t size:{32u,64u}){
   kernel.append(1,{size*cells},size);
   assert(dispatchX==oldX&&dispatchY==oldY);
  }
 }
 for(uint32_t size:{32u,64u}){
  const uint32_t maxCells=UINT32_MAX/size;
  kernel.append(1,{maxCells*size},size);
  assert(uint64_t(dispatchX)*dispatchY>=maxCells);
 }
 try { kernel.append(1,{1},0); assert(false); } catch(const std::invalid_argument&) {}
}
'''
        with tempfile.TemporaryDirectory(prefix="vectorwarp-tbd-dispatch-") as directory:
            executable = str(Path(directory) / "test")
            program = fixture + selector + "struct Kernel { uint64_t pipeline=1,layout=2,set=3;\n" + method + "};\n" + checks
            subprocess.run([shutil.which("c++"), "-std=c++17", "-x", "c++", "-", "-o", executable],
                           input=program, text=True, check=True, capture_output=True, timeout=20)
            subprocess.run([executable], check=True, capture_output=True, timeout=5)

    def test_input_reset_keeps_immutable_offsets(self):
        source = (ROOT / "core/GpuPostprocess.private.h").read_text()
        reset = source.split(" void appendInputReset(", 1)[1].split(" void completeInputReset", 1)[0]
        self.assertNotIn("35*4", reset)
        self.assertNotIn("metadata_->bytes", reset)

    def test_resident_only_alias_and_lifetime_order(self):
        source = (ROOT / "core/VulkanBackend.private.cpp").read_text()
        self.assertIn("uint64_t elements = n + 2*n*c + b*c + b*(1+c);", source)
        self.assertIn("if (!resident) elements += n + 2*n*c;", source)
        batch = source.split('check(vkBeginCommandBuffer(batch_,&begin)', 1)[1].split('check(vkEndCommandBuffer(batch_)', 1)[0]
        self.assertEqual(batch.count("appendCorrelations(batch_)"), 2)
        self.assertLess(batch.rindex("appendCorrelations(batch_)"), batch.index("appendCorrectionAndMerge(batch_,"))
        self.assertNotIn("appendCorrelations", batch.split("appendCorrectionAndMerge(batch_,", 1)[1])

    def test_native_baseline_is_tile_consumed_and_recomputed(self):
        source = (ROOT / "core/GpuNativeRefinement.private.h").read_text()
        members = source.split("class Refinement", 1)[1].split("public:", 1)[0]
        constructor = source.split("Refinement(Context&", 1)[1].split(
            "Buffer& borrowedReference", 1)[0]
        overlap = source.split("void appendOverlapSave48(", 1)[1].split(
            "void appendAutoFft(", 1)[0]
        baseline = source.split("void appendBaseline(", 1)[1].split(
            "void appendResidual", 1)[0]
        merge = source.split("void appendCorrectionAndMerge(", 1)[1].split("\n};", 1)[0]
        self.assertIn("baseline_=buffer(uint64_t(samples_)*channels_*8);", constructor)
        self.assertIn("baselineLo_=buffer(uint64_t(samples_)*channels_*8);", constructor)
        self.assertNotIn("uint64_t(samples)*channels*16", constructor)
        self.assertIn("appendOverlapSave48(command, true)", baseline)
        self.assertIn("appendOverlapSave48(command, false, flag)", merge)
        self.assertIn("weightsPack_->append", overlap)
        self.assertIn("appendAutoFft(command, channels_, -1)", overlap)
        self.assertIn("residualFromWork_->append", overlap)
        self.assertIn("mergeBaselineAndWork_->append", overlap)
        self.assertIn("Buffer& borrowedReference() { return *cache_; }", source)

    def test_recomputed_weight_fft_coverage_is_consistent(self):
        backend = (ROOT / "core/VulkanBackend.private.cpp").read_text()
        proof = (ROOT / "src/process/ambiguity/GpuResidentProof.cpp").read_text()
        self.assertIn("status[gpu_native::weightFfts]!=2*active", backend)
        self.assertIn("x.nativeStatus[9]==2*active", proof)

    def test_actual_admission_includes_tracker_and_cleans_before_retry(self):
        source = (ROOT / "core/GpuResidentFrame.private.h").read_text()
        attempts = source.split("for(uint32_t c=ceiling;c>0;--c)", 1)[1].split("if(!work_)", 1)[0]
        self.assertNotIn("if(required>budget-ambiguityBytes)", attempts)
        self.assertLess(attempts.index("make_unique<gpu_tracker::Stage>"), attempts.index("break;"))
        self.assertIn("tracker_.reset();candidateMerge_.reset();detectionReadback_.reset();work_.reset();", attempts)
        self.assertIn("clearRejection()", attempts)
        self.assertIn("required_total_at_least_bytes=", attempts)
        self.assertIn("heap_used_at_rejection=", attempts)

    def test_caps_remain_unchanged_and_diagnostics_are_lower_bounds(self):
        source = (ROOT / "src/process/ambiguity/GpuMemory.h").read_text()
        self.assertIn("maximumDeviceBytes = 6ULL << 30", source)
        self.assertIn("std::min(maximumDeviceBytes, heapBytes / 4)", source)
        self.assertIn("bytes>UINT64_MAX-used_?UINT64_MAX:used_+bytes", source)
        self.assertIn('reject(type,bytes,"device-budget")', source)
        self.assertIn('reject(type,bytes,"heap-budget")', source)
        self.assertIn('reject(type,bytes,"vulkan-allocation")', source)

    def test_native_regressions_compare_old_gpu_math_and_clutter_bytes(self):
        source = (ROOT / "test/gpu/TestGpuTbdFractional.cpp").read_text()
        self.assertIn("legacyTbd=std::make_unique<Kernel>", source)
        self.assertIn("std::memcmp(first.data(),observed.data()", source)
        self.assertIn("std::memcmp(expectedScratch.data(),scratch.mapped", source)
        self.assertIn('restoreGeometry("layout(local_size_x=64)","layout(local_size_x=32)",1);', source)
        self.assertIn("boundary:{31u,63u}", source)
        self.assertIn("firstFlags==flags&&firstMotion==motion", source)
        self.assertIn("fixture.parity(h,-.566,8,8,16)", source)
        self.assertIn("std::memcmp(staging.mapped,expected.data()", source)
        self.assertIn("for(uint32_t active:{2u,1u})", source)


if __name__ == "__main__":
    unittest.main()
