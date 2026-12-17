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
        self.assertIn("appendOverlapSave48(command, true, 0u, sampleLimit)", baseline)
        self.assertIn("sampleLimit >= bins_ && sampleLimit < samples_", overlap)
        self.assertIn("effSamples = limited ? sampleLimit : samples_", overlap)
        self.assertIn("effChannels = limited ? 1u : channels_", overlap)
        self.assertIn("effBlocks = (effSamples + hop_ - 1u) / hop_", overlap)
        self.assertIn("first < effBlocks", overlap)
        self.assertIn("channel < effChannels", overlap)
        self.assertIn("appendOverlapSave48(command, false, flag)", merge)
        self.assertIn("weightsPack_->append", overlap)
        self.assertIn("appendAutoFft(command, effChannels, -1)", overlap)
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
        self.assertIn("maximumDeviceBytes = 64ULL << 30", source)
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

    @unittest.skipUnless(shutil.which("c++"), "C++ compiler required for parallel kernel compile mock")
    def test_parallel_kernel_compile_cache_merge_and_failure_cleanup(self):
        source = (ROOT / "src/process/ambiguity/VulkanResources.private.h").read_text()
        block = "struct CompiledKernel {" + source.split("struct CompiledKernel {", 1)[1].split(
            "\n[[maybe_unused]] inline bool ensureVerifiedFma", 1)[0]
        fixture = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
using VkDevice = uint64_t;
using VkShaderModule = uint64_t;
using VkDescriptorSetLayout = uint64_t;
using VkDescriptorPool = uint64_t;
using VkDescriptorSet = uint64_t;
using VkPipelineLayout = uint64_t;
using VkPipeline = uint64_t;
using VkPipelineCache = uint64_t;
using VkCommandBuffer = uint64_t;
using VkBuffer = uint64_t;
using VkResult = int;
using VkStructureType = int;
constexpr uint64_t VK_NULL_HANDLE = 0;
constexpr int VK_SUCCESS = 0, VK_ERROR_OUT_OF_HOST_MEMORY = -1;
constexpr int VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO = 1;
constexpr int VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO = 2;
constexpr int VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO = 3;
constexpr int VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO = 4;
constexpr int VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO = 5;
constexpr int VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO = 6;
constexpr int VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO = 7;
constexpr int VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET = 8;
constexpr int VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO = 9;
constexpr int VK_DESCRIPTOR_TYPE_STORAGE_BUFFER = 1;
constexpr int VK_SHADER_STAGE_COMPUTE_BIT = 1;
constexpr int VK_PIPELINE_BIND_POINT_COMPUTE = 1;
struct VkSpecializationInfo { uint32_t dummy = 0; };
struct VkShaderModuleCreateInfo { VkStructureType sType; size_t codeSize; const uint32_t* pCode; };
struct VkDescriptorSetLayoutBinding { uint32_t binding; int descriptorType; uint32_t descriptorCount; int stageFlags; void* pImmutableSamplers; };
struct VkDescriptorSetLayoutCreateInfo { VkStructureType sType; size_t bindingCount; const VkDescriptorSetLayoutBinding* pBindings; };
struct VkPushConstantRange { int stageFlags; uint32_t offset; uint32_t size; };
struct VkPipelineLayoutCreateInfo { VkStructureType sType; uint32_t setLayoutCount; const VkDescriptorSetLayout* pSetLayouts; uint32_t pushConstantRangeCount; const VkPushConstantRange* pPushConstantRanges; };
struct VkPipelineShaderStageCreateInfo { VkStructureType sType; const void* pNext; uint32_t flags; int stage; VkShaderModule module; const char* pName; const VkSpecializationInfo* pSpecializationInfo; };
struct VkComputePipelineCreateInfo { VkStructureType sType; VkPipelineShaderStageCreateInfo stage; VkPipelineLayout layout; };
struct VkDescriptorPoolSize { int type; uint32_t descriptorCount; };
struct VkDescriptorPoolCreateInfo { VkStructureType sType; uint32_t maxSets; uint32_t poolSizeCount; const VkDescriptorPoolSize* pPoolSizes; };
struct VkDescriptorSetAllocateInfo { VkStructureType sType; VkDescriptorPool descriptorPool; uint32_t descriptorSetCount; const VkDescriptorSetLayout* pSetLayouts; };
struct VkDescriptorBufferInfo { VkBuffer buffer; uint64_t offset; uint64_t range; };
struct VkWriteDescriptorSet { VkStructureType sType; VkDescriptorSet dstSet; uint32_t dstBinding; uint32_t descriptorCount; int descriptorType; const VkDescriptorBufferInfo* pBufferInfo; };
struct VkPipelineCacheCreateInfo { VkStructureType sType; size_t initialDataSize; const void* pInitialData; };
using glslang_messages_t = int;
constexpr int GLSLANG_SOURCE_GLSL = 1, GLSLANG_STAGE_COMPUTE = 1, GLSLANG_CLIENT_VULKAN = 1, GLSLANG_TARGET_VULKAN_1_0 = 1, GLSLANG_TARGET_SPV = 1, GLSLANG_TARGET_SPV_1_0 = 1, GLSLANG_NO_PROFILE = 0, GLSLANG_MSG_SPV_RULES_BIT = 1, GLSLANG_MSG_VULKAN_RULES_BIT = 2;
struct glslang_input_t { int language, stage, client, client_version, target_language, target_language_version; const char* code; int default_version, default_profile; glslang_messages_t messages; const void* resource; };
struct glslang_shader_t { std::string code; };
struct glslang_program_t { std::vector<uint32_t> spv{1, 2, 3, 4}; };
const void* glslang_default_resource() { static int x = 0; return &x; }
glslang_shader_t* glslang_shader_create(const glslang_input_t* in) { return new glslang_shader_t{in->code ? in->code : ""}; }
void glslang_shader_delete(glslang_shader_t* s) { delete s; }
int glslang_shader_preprocess(glslang_shader_t* s, const glslang_input_t*) { return s->code.find("BAD_GLSL") == std::string::npos; }
int glslang_shader_parse(glslang_shader_t*, const glslang_input_t*) { return 1; }
const char* glslang_shader_get_info_log(glslang_shader_t*) { return "bad glsl"; }
const char* glslang_shader_get_info_debug_log(glslang_shader_t*) { return ""; }
glslang_program_t* glslang_program_create() { return new glslang_program_t{}; }
void glslang_program_delete(glslang_program_t* p) { delete p; }
void glslang_program_add_shader(glslang_program_t*, glslang_shader_t*) {}
int glslang_program_link(glslang_program_t*, glslang_messages_t) { return 1; }
const char* glslang_program_get_info_log(glslang_program_t*) { return ""; }
const char* glslang_program_get_info_debug_log(glslang_program_t*) { return ""; }
void glslang_program_SPIRV_generate(glslang_program_t*, int) {}
size_t glslang_program_SPIRV_get_size(glslang_program_t* p) { return p->spv.size(); }
const uint32_t* glslang_program_SPIRV_get_ptr(glslang_program_t* p) { return p->spv.data(); }
namespace float_float {
bool usesFloatFloat(const char*) { return false; }
std::string withFma(const char* s, bool, bool) { return s ? s : ""; }
std::vector<uint32_t> decorateFmaNoContraction(const uint32_t*, size_t) { return {}; }
}
struct Buffer { VkBuffer handle = 1; uint64_t bytes = 64; };
std::atomic<uint64_t> nextHandle{10};
std::atomic<int> liveShaders{0}, liveSetLayouts{0}, liveLayouts{0}, livePipelines{0}, livePools{0}, liveCaches{0};
std::atomic<int> inFlightPipelines{0}, maxConcurrentPipelines{0}, mergeCalls{0}, mergedCacheCount{0};
std::atomic<int> failPipelineAfter{-1}, pipelineCalls{0}, failAllocAfter{-1}, allocCalls{0};
struct Quarantine {
  void retireKernel(VkDevice, VkPipeline& p, VkShaderModule& s, VkPipelineLayout& l, VkDescriptorPool& pool, VkDescriptorSetLayout& sl) {
    if (p) { --livePipelines; p = 0; }
    if (s) { --liveShaders; s = 0; }
    if (l) { --liveLayouts; l = 0; }
    if (pool) { --livePools; pool = 0; }
    if (sl) { --liveSetLayouts; sl = 0; }
  }
};
struct Context { VkDevice device = 1; VkPipelineCache pipelineCache = 999; bool verifiedFmaExactOps = false; Quarantine quarantine; struct { struct { struct { uint64_t maxStorageBufferRange = 0xffffffffull; uint32_t maxPerStageDescriptorStorageBuffers = 32; uint32_t maxDescriptorSetStorageBuffers = 32; } limits; } properties; } candidate; };
bool ensureVerifiedFma(Context&) { return false; }
void check(VkResult r, const char* op) { if (r != VK_SUCCESS) throw std::runtime_error(op); }
VkResult vkGetPipelineCacheData(VkDevice, VkPipelineCache, size_t* sz, void* data) {
  static const uint8_t seed[4]{1, 2, 3, 4};
  if (!data) { *sz = 4; return VK_SUCCESS; }
  std::memcpy(data, seed, 4); *sz = 4; return VK_SUCCESS;
}
VkResult vkCreatePipelineCache(VkDevice, const VkPipelineCacheCreateInfo* ci, void*, VkPipelineCache* out) {
  assert(ci->initialDataSize == 4); ++liveCaches; *out = ++nextHandle; return VK_SUCCESS;
}
void vkDestroyPipelineCache(VkDevice, VkPipelineCache c, void*) { if (c) --liveCaches; }
VkResult vkMergePipelineCaches(VkDevice, VkPipelineCache, uint32_t n, const VkPipelineCache*) {
  ++mergeCalls; mergedCacheCount += int(n); return VK_SUCCESS;
}
VkResult vkCreateShaderModule(VkDevice, const VkShaderModuleCreateInfo*, void*, VkShaderModule* out) { ++liveShaders; *out = ++nextHandle; return VK_SUCCESS; }
void vkDestroyShaderModule(VkDevice, VkShaderModule s, void*) { if (s) --liveShaders; }
VkResult vkCreateDescriptorSetLayout(VkDevice, const VkDescriptorSetLayoutCreateInfo*, void*, VkDescriptorSetLayout* out) { ++liveSetLayouts; *out = ++nextHandle; return VK_SUCCESS; }
void vkDestroyDescriptorSetLayout(VkDevice, VkDescriptorSetLayout s, void*) { if (s) --liveSetLayouts; }
VkResult vkCreatePipelineLayout(VkDevice, const VkPipelineLayoutCreateInfo*, void*, VkPipelineLayout* out) { ++liveLayouts; *out = ++nextHandle; return VK_SUCCESS; }
void vkDestroyPipelineLayout(VkDevice, VkPipelineLayout l, void*) { if (l) --liveLayouts; }
VkResult vkCreateComputePipelines(VkDevice, VkPipelineCache, uint32_t, const VkComputePipelineCreateInfo*, void*, VkPipeline* out) {
  int cur = ++inFlightPipelines;
  int prev = maxConcurrentPipelines.load();
  while (cur > prev && !maxConcurrentPipelines.compare_exchange_weak(prev, cur)) {}
  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  --inFlightPipelines;
  int n = ++pipelineCalls;
  int lim = failPipelineAfter.load();
  if (lim > 0 && n >= lim) return VK_ERROR_OUT_OF_HOST_MEMORY;
  ++livePipelines; *out = ++nextHandle; return VK_SUCCESS;
}
void vkDestroyPipeline(VkDevice, VkPipeline p, void*) { if (p) --livePipelines; }
VkResult vkCreateDescriptorPool(VkDevice, const VkDescriptorPoolCreateInfo*, void*, VkDescriptorPool* out) { ++livePools; *out = ++nextHandle; return VK_SUCCESS; }
VkResult vkAllocateDescriptorSets(VkDevice, const VkDescriptorSetAllocateInfo* info, VkDescriptorSet* out) {
  int n = ++allocCalls;
  int lim = failAllocAfter.load();
  if (lim > 0 && n >= lim) return VK_ERROR_OUT_OF_HOST_MEMORY;
  for (uint32_t i = 0; i < info->descriptorSetCount; ++i) out[i] = ++nextHandle;
  return VK_SUCCESS;
}
void vkUpdateDescriptorSets(VkDevice, uint32_t, const VkWriteDescriptorSet*, uint32_t, void*) {}
void vkCmdBindPipeline(VkCommandBuffer, int, VkPipeline) {}
void vkCmdBindDescriptorSets(VkCommandBuffer, int, VkPipelineLayout, uint32_t, uint32_t, const VkDescriptorSet*, uint32_t, void*) {}
void vkCmdPushConstants(VkCommandBuffer, VkPipelineLayout, int, uint32_t, uint32_t, const void*) {}
void vkCmdDispatch(VkCommandBuffer, uint32_t, uint32_t, uint32_t) {}
struct Push { uint32_t count, range, doppler, delays; int32_t delayMin; };
'''
        main = r'''
int main() {
  Context ctx{}; Buffer buf{}; std::vector<Buffer*> bufs{&buf};
  setenv("BLAH2_GPU_COMPILE_THREADS", "4", 1);
  // 1. Parallel compile with sparse nullptr slot + cache merge + clean destruction
  {
    std::vector<KernelSpec> specs;
    for (int i = 0; i < 8; ++i) specs.push_back(KernelSpec{i == 3 ? nullptr : "void main(){}", bufs});
    auto kernels = createKernelsParallel(ctx, specs);
    assert(kernels.size() == 8 && kernels[3] == nullptr);
    for (int i = 0; i < 8; ++i) if (i != 3) assert(kernels[i] && kernels[i]->pipeline != 0);
    assert(maxConcurrentPipelines.load() >= 2);
    assert(mergeCalls.load() == 1 && mergedCacheCount.load() == 4 && liveCaches.load() == 0);
  }
  assert(liveShaders == 0 && liveSetLayouts == 0 && liveLayouts == 0 && livePipelines == 0 && livePools == 0 && liveCaches == 0);
  // 2. Mid-batch pipeline compile failure cleans up ALL handles and thread caches
  pipelineCalls = 0; failPipelineAfter = 3;
  {
    std::vector<KernelSpec> specs(8, KernelSpec{"void main(){}", bufs});
    bool threw = false;
    try { (void)createKernelsParallel(ctx, specs); } catch (const std::exception&) { threw = true; }
    assert(threw);
  }
  assert(liveShaders == 0 && liveSetLayouts == 0 && liveLayouts == 0 && livePipelines == 0 && livePools == 0 && liveCaches == 0);
  // 3. Mid-adoption descriptor allocation failure cleans up unadopted handles + constructed kernels
  failPipelineAfter = -1; allocCalls = 0; failAllocAfter = 3;
  {
    std::vector<KernelSpec> specs(6, KernelSpec{"void main(){}", bufs});
    bool threw = false;
    try { (void)createKernelsParallel(ctx, specs); } catch (const std::exception&) { threw = true; }
    assert(threw);
  }
  assert(liveShaders == 0 && liveSetLayouts == 0 && liveLayouts == 0 && livePipelines == 0 && livePools == 0 && liveCaches == 0);
  // 4. Deterministic single-thread fallback (BLAH2_GPU_COMPILE_THREADS=1)
  failAllocAfter = -1; maxConcurrentPipelines = 0; setenv("BLAH2_GPU_COMPILE_THREADS", "1", 1);
  {
    std::vector<KernelSpec> specs(4, KernelSpec{"void main(){}", bufs});
    auto kernels = createKernelsParallel(ctx, specs);
    assert(kernels.size() == 4 && maxConcurrentPipelines.load() == 1);
  }
  assert(liveShaders == 0 && liveSetLayouts == 0 && liveLayouts == 0 && livePipelines == 0 && livePools == 0 && liveCaches == 0);
  // 5. Cross-stage PrecompiledKernelScope: dedup, hit without recompile, mismatch miss, unconsumed cleanup
  setenv("BLAH2_GPU_COMPILE_THREADS", "4", 1);
  pipelineCalls = 0; maxConcurrentPipelines = 0;
  {
    PrecompiledKernelScope scope(ctx);
    std::string big(4096, ' '); big = "void main(){/*big*/" + big + "}";
    std::string small = "void main(){/*small*/}";
    std::string unused = "void main(){/*unused*/}";
    scope.precompile({
      {small, 1u, sizeof(Push)}, {big, 1u, sizeof(Push)},
      {big, 1u, sizeof(Push)}, // duplicate must compile only once
      {unused, 1u, sizeof(Push)},
    });
    assert(pipelineCalls.load() == 3);
    assert(livePipelines.load() == 3);
    // Single-kernel constructor consumes precompiled entry without calling vkCreateComputePipelines again
    Kernel k1(ctx, big.c_str(), bufs);
    assert(pipelineCalls.load() == 3);
    // Parallel creator consumes precompiled entry for small, compiles only the unprecompiled second copy
    std::vector<KernelSpec> ks{{small.c_str(), bufs}, {big.c_str(), bufs}};
    auto built = createKernelsParallel(ctx, ks);
    assert(pipelineCalls.load() == 4);
    assert(built[0] && built[1]);
    // Different binding count misses precompiled entry cleanly
    std::vector<Buffer*> twoBufs{&buf, &buf};
    Kernel kMismatch(ctx, unused.c_str(), twoBufs);
    assert(pipelineCalls.load() == 5);
  }
  // Scope exit must destroy unconsumed `unused` (1-binding) handle cleanly too!
  assert(liveShaders == 0 && liveSetLayouts == 0 && liveLayouts == 0 && livePipelines == 0 && livePools == 0 && liveCaches == 0);
  // 6. H1: Kernel rejects storage buffers exceeding maxStorageBufferRange and excessive descriptor counts
  {
    Buffer huge{99, (4ull << 30) + 16ull};
    std::vector<Buffer*> hugeBufs{&huge};
    bool threwRange = false;
    try { Kernel k(ctx, "void main(){}", hugeBufs); } catch (const std::exception&) { threwRange = true; }
    assert(threwRange);
    Context smallDesc = ctx;
    smallDesc.candidate.properties.limits.maxPerStageDescriptorStorageBuffers = 1;
    std::vector<Buffer*> twoBufs{&buf, &buf};
    pipelineCalls = 0;
    bool threwDesc = false;
    try { Kernel k(smallDesc, "void main(){}", twoBufs); } catch (const std::exception&) { threwDesc = true; }
    assert(threwDesc && pipelineCalls.load() == 0);
  }
  assert(liveShaders == 0 && liveSetLayouts == 0 && liveLayouts == 0 && livePipelines == 0 && livePools == 0 && liveCaches == 0);
  return 0;
}
'''
        with tempfile.TemporaryDirectory() as temporary:
            cpp = Path(temporary) / "parallel_kernel_contract.cpp"
            exe = Path(temporary) / "parallel_kernel_contract"
            cpp.write_text(fixture + "\n" + block + "\n" + main, encoding="utf-8")
            subprocess.run(
                ["c++", "-std=c++20", "-pthread", "-I", str(ROOT / "src/process/ambiguity"), str(cpp), "-o", str(exe)],
                check=True,
            )
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
