// Exact overlap-save gather regression: independent full-output CPU oracle,
// batch-interval accounting, and (explicit --software only) production GLSL.
// The CPU target needs no Vulkan, worker, receiver, or runtime configuration.
#include "process/ambiguity/GpuWidebandGather.h"
#include <chrono>
#include <cstring>
#include <iostream>
#include <limits>

#ifdef VECTORWARP_TEST_GATHER_VULKAN
#define VECTORWARP_GPU_FP32_MODULE 1
#include "../../core/VulkanBackend.private.cpp"
#undef VECTORWARP_GPU_FP32_MODULE
#include "../../core/GpuWidebandStage.private.h"

namespace blah2::wideband_stage {
namespace {
struct PackedSc16Qualification {
 static void run(const std::shared_ptr<Context>& context){
  using Clock=std::chrono::steady_clock;
  constexpr uint32_t channels=2,capacity=600013;
  constexpr uint32_t rate=30720000;
  const auto taps=wideband_gpu::designFilter(rate,6144000,6000000,24);
  const wideband_gpu::Config config{rate,channels,capacity,{
    {509000000,5,-6000000,taps},{515000000,5,0,taps}}};
  VulkanWideband baseline(context,config,true),packed(context,config,true);
  Buffer readback(*context,VkDeviceSize(capacity)*channels*sizeof(std::complex<float>),
    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  const auto require=[](bool ok,const char* message){
   if(!ok)throw std::runtime_error(message);
  };
  auto download=[&](Buffer& source,const VkBufferCopy* copies,uint32_t count,VkDeviceSize bytes){
   auto cmd=packed.cmds_.command;
   check(vkResetCommandBuffer(cmd,0),"packed qualification reset");
   VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   check(vkBeginCommandBuffer(cmd,&begin),"packed qualification begin");
   barrier(cmd);
   vkCmdCopyBuffer(cmd,source.handle,readback.handle,count,copies);
   VulkanWideband::stageBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,
     VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_READ_BIT);
   check(vkEndCommandBuffer(cmd),"packed qualification end");
   packed.submit(cmd);
   readback.invalidate(0,bytes);
   return readback.mapped;
  };
  std::cout<<"packed_sc16 direct_fft_input="<<packed.readOverlap_
    <<" staged_device_copy="<<!context->topology.unifiedDirect<<'\n';
  uint64_t first=UINT64_C(168572077290),epoch=1;
  for(uint32_t n:{65539u,7u,capacity,127u}){
   if(n==127){++epoch;first+=19;}
   std::vector<std::vector<uint32_t>> words(channels,std::vector<uint32_t>(n));
   std::vector<std::vector<std::complex<float>>> decoded(channels,std::vector<std::complex<float>>(n));
   PackedSc16View packedInput{{},n};
   wideband_gpu::Backend::InputView floatInput{{},n};
   for(uint32_t c=0;c<channels;++c){
    for(uint32_t j=0;j<n;++j){
     // Odd multipliers permute all 65,536 words in each component and channel.
     const uint32_t i=(j*19u+c*17239u)&0xffffu,q=(j*29u+c*12379u+32768u)&0xffffu;
     words[c][j]=i|(q<<16u);
     const auto convert=[](uint32_t word){return float(int(word)-(word>=32768u?65536:0))/32768.0f;};
     decoded[c][j]={convert(i),convert(q)};
    }
    packedInput.channels.push_back(words[c].data());
    floatInput.channels.push_back(decoded[c].data());
   }
   const auto t0=Clock::now();
   const auto expected=baseline.processDevice(floatInput,first,epoch);
   const auto t1=Clock::now();
   const auto measured=packed.processPackedDevice(packedInput,first,epoch);
   const auto t2=Clock::now();
   require(measured.dispatch.outputElements==expected.dispatch.outputElements,"Packed output count differs");
   std::array<VkBufferCopy,channels> ranges{};
   const VkDeviceSize pitch=VkDeviceSize(n)*sizeof(std::complex<float>);
   for(uint32_t c=0;c<channels;++c)
    ranges[c]={(VkDeviceSize(c)*packed.stride_+packed.overlap_)*sizeof(std::complex<float>),c*pitch,pitch};
   const auto* raw=static_cast<const std::complex<float>*>(
     download(*packed.raw_,ranges.data(),channels,pitch*channels));
   for(uint32_t c=0;c<channels;++c)
    require(std::memcmp(raw+c*n,decoded[c].data(),pitch)==0,"Decoded SC16 differs bitwise");
   const VkBufferCopy output{0,0,measured.dispatch.outputElements*sizeof(std::complex<float>)};
   std::vector<uint8_t> oracle(output.size);
   std::memcpy(oracle.data(),download(baseline.deviceBuffer(expected),&output,1,output.size),output.size);
   require(std::memcmp(download(packed.deviceBuffer(measured),&output,1,output.size),
     oracle.data(),output.size)==0,"Packed channelized IQ differs bitwise");
   std::cout<<"packed_sc16 samples_per_channel="<<n<<" staging_bytes="<<4ULL*n*channels
     <<" baseline_bytes="<<8ULL*n*channels
     <<" baseline_ms="<<std::chrono::duration<double,std::milli>(t1-t0).count()
     <<" packed_ms="<<std::chrono::duration<double,std::milli>(t2-t1).count()<<'\n';
   first+=n;
  }
  std::cout<<"PASS packed SC16 exact raw and wideband parity\n";
 }
};
}
}
#endif

namespace
{
using namespace blah2::wideband_gpu;
using Samples = std::vector<std::complex<float>>;
uint64_t checks = 0;
void require(bool ok, const char* message)
{
  ++checks;
  if (!ok) throw std::runtime_error(message);
}

uint64_t roundedInvocations(uint32_t count)
{
  // Kernel::appendWide uses a 2-D grid above 65535 workgroups.
  const uint64_t groups = (uint64_t(count) + 127) / 128;
  if (!groups) return 0;
  const uint64_t x = std::min<uint64_t>(groups, 65535);
  return x * ((groups + x - 1) / x) * 128;
}

struct Accounting
{
  uint64_t oldLogical = 0, logical = 0, oldRounded = 0, rounded = 0;
  uint64_t oldDispatches = 0, dispatches = 0;
  void batch(uint32_t outputs)
  {
    oldLogical += outputs;
    oldRounded += roundedInvocations(outputs);
    oldDispatches += outputs != 0;
  }
  void gather(uint32_t count, uint32_t channels)
  {
    logical += uint64_t(count) * channels;
    rounded += roundedInvocations(count) * channels;
    dispatches += count != 0;
  }
};

void intervalOracle()
{
  for (uint32_t decimation : {1u, 2u, 3u, 5u, 7u, 200u})
    for (uint32_t remainder = 0; remainder < decimation; ++remainder)
      for (uint32_t hop : {1u, 2u, 7u, 16u, 31u})
        for (uint32_t samples : {0u, 1u, 2u, 7u, 8u, 31u, 32u, 127u})
          for (uint32_t blocks : {1u, 2u, 3u, 8u})
          {
            LaneDispatch lane{};
            lane.firstRemainder = remainder;
            lane.decimation = decimation;
            lane.outputSamples = remainder < samples ?
              1 + (samples - remainder - 1) / decimation : 0;
            const uint32_t totalBlocks = (samples + hop - 1) / hop;
            uint32_t covered = 0;
            for (uint32_t first = 0; first < totalBlocks; first += blocks)
            {
              const uint32_t active = std::min(blocks, totalBlocks - first);
              const auto range = gatherRange(lane, first, active, hop);
              require(range.firstOutput == covered, "Gather intervals leave a gap or overlap");
              uint32_t expected = 0;
              for (uint32_t output = 0; output < lane.outputSamples; ++output)
              {
                const uint64_t input = remainder + uint64_t(output) * decimation;
                const bool owned = input / hop >= first && input / hop < first + active;
                const bool selected = output >= range.firstOutput &&
                  output - range.firstOutput < range.outputSamples;
                require(owned == selected, "Batch range disagrees with full-output oracle");
                expected += owned;
              }
              require(expected == range.outputSamples, "Batch invocation count differs");
              covered += range.outputSamples;
            }
            require(covered == lane.outputSamples, "Final partial batch lost an output");
          }
  // Exercise widened bounds without allocating the corresponding signal bank.
  LaneDispatch large{};
  large.outputSamples = UINT32_MAX;
  large.decimation = 1;
  const auto end = gatherRange(large, UINT32_MAX - 2, 4, 1);
  require(end.firstOutput == UINT32_MAX - 2 && end.outputSamples == 2,
    "Padded final block bound overflowed");
  require(gatherRange(large, 0, 0, 31).outputSamples == 0, "Empty interval is nonempty");
}

#ifdef VECTORWARP_TEST_GATHER_VULKAN
blah2::Candidate softwareCandidate(blah2::Instance& instance)
{
  uint32_t count = 0;
  blah2::check(vkEnumeratePhysicalDevices(instance.handle, &count, nullptr), "device count");
  std::vector<VkPhysicalDevice> devices(count);
  blah2::check(vkEnumeratePhysicalDevices(instance.handle, &count, devices.data()), "device discovery");
  for (auto device : devices)
  {
    blah2::Candidate candidate{};
    candidate.physical = device;
    vkGetPhysicalDeviceProperties(device, &candidate.properties);
    if (candidate.properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) continue;
    candidate.info = {"test-only-software", candidate.properties.deviceName, UINT64_C(1) << 30};
    uint32_t families = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(device, &families, nullptr);
    std::vector<VkQueueFamilyProperties> queues(families);
    vkGetPhysicalDeviceQueueFamilyProperties(device, &families, queues.data());
    for (uint32_t i = 0; i < families; ++i)
      if (queues[i].queueCount && (queues[i].queueFlags & VK_QUEUE_COMPUTE_BIT))
      {
        candidate.queue = i;
        return candidate;
      }
  }
  throw std::runtime_error("--software requires CPU Vulkan; physical devices forbidden");
}

struct ShaderRunner
{
  blah2::Context& context;
  blah2::Buffer work, output;
  std::unique_ptr<blah2::Kernel> kernel;
  explicit ShaderRunner(blah2::Context& c) : context(c),
    work(c, 1 << 20, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT),
    output(c, 1 << 20, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
  {
    const auto source = gatherShaderSource();
    kernel = std::make_unique<blah2::Kernel>(context, source.c_str(),
      std::vector<blah2::Buffer*>{&work, &output}, sizeof(GatherPush));
  }
  void run(uint32_t channels, const Samples& values,
    const std::vector<GatherPush>& dispatches, Samples& actual)
  {
    if (dispatches.empty()) return;
    require(values.size() * sizeof(values[0]) <= work.bytes, "Test work capacity exceeded");
    require(actual.size() * sizeof(actual[0]) <= output.bytes, "Test output capacity exceeded");
    std::memcpy(work.mapped, values.data(), values.size() * sizeof(values[0]));
    std::memcpy(output.mapped, actual.data(), actual.size() * sizeof(actual[0]));
    for (auto* buffer : {&work, &output}) buffer->flush(0, buffer->bytes);
    VkCommandBuffer command = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo allocation{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocation.commandPool = context.pool;
    allocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocation.commandBufferCount = 1;
    blah2::check(vkAllocateCommandBuffers(context.device, &allocation, &command), "gather allocation");
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    blah2::check(vkBeginCommandBuffer(command, &begin), "gather begin");
    for (const auto& push : dispatches) kernel->appendWide(command, push, push.samples, channels);
    VkMemoryBarrier read{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    read.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    read.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
      0, 1, &read, 0, nullptr, 0, nullptr);
    blah2::check(vkEndCommandBuffer(command), "gather end");
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &command;
    blah2::check(vkQueueSubmit(context.queue, 1, &submit, context.fence), "gather submit");
    blah2::check(vkWaitForFences(context.device, 1, &context.fence, VK_TRUE, UINT64_C(5000000000)), "gather wait");
    blah2::check(vkResetFences(context.device, 1, &context.fence), "gather fence reset");
    output.invalidate(0, output.bytes);
    std::memcpy(actual.data(), output.mapped, actual.size() * sizeof(actual[0]));
    vkFreeCommandBuffers(context.device, context.pool, 1, &command);
  }
};
ShaderRunner* shaderRunner = nullptr;

// Exercise the actual first/last FFT passes, including both Stockham parities,
// the single-pass inverse and the two-pass inverse. A one-tap lane forces
// the zero-history phase wrap. The ordinary FIR also exercises the prefix.
void transformOracle(const std::shared_ptr<blah2::Context>& context)
{
  constexpr uint32_t rate = 16384;
  const auto signal = [](uint64_t t, uint32_t ch) {
    return std::complex<float>(float(int((t * 3 + ch) % 19) - 9) / 11,
                               float(int((t * 5 + ch) % 17) - 8) / 13);
  };
  const auto checkPlan = [&](const Config& cfg) {
    blah2::wideband_stage::VulkanWideband stage(context, cfg, false);
    const auto d = cfg.lanes.front().decimation;
    const auto& taps = cfg.lanes.front().taps;
    stage.wake();
    uint64_t first = 1024, start = first;
    for (uint32_t n : {cfg.maxInputSamples, 63u, 129u, 7u})
    {
      if (n == 7) { first += 2; start = first; }
      std::vector<Samples> input(cfg.channels, Samples(n));
      for (uint32_t c = 0; c < cfg.channels; ++c)
        for (uint32_t j = 0; j < n; ++j) input[c][j] = signal(first + j, c);
      const auto result = stage.process(input, first);
      const uint64_t t0 = first + (d - first % d) % d;
      require(result.size() == cfg.lanes.size(), "Transform lane count");
      for (uint32_t lane = 0; lane < cfg.lanes.size(); ++lane)
      {
        require(result[lane].firstInputSample == t0, "Transform phase");
        for (uint32_t c = 0; c < cfg.channels; ++c)
        {
          const auto& samples = result[lane].channels.at(c);
          require(samples.size() == (first + n - t0 + d - 1) / d, "Transform output size");
          for (uint32_t j = 0; j < samples.size(); ++j)
          {
            const auto t = t0 + d * j;
            std::complex<double> expected{};
            for (uint32_t k = 0; k < taps.size() && k <= t - start; ++k)
              expected += taps[k] * std::complex<double>(signal(t - k, c)) *
                blah2::channelizer::mixerTurn(t - k, cfg.lanes[lane].centerOffsetHz, cfg.inputRateHz);
            require(std::abs(std::complex<double>(samples[j]) - expected) < 2e-5,
              "Shared FFT output differs from absolute-phase FIR");
          }
        }
      }
      first += n;
    }
  };
  for (uint32_t inverse : {4u, 8u, 16u, 256u, 1024u})
    for (bool oneTap : {false, true})
    {
      const auto taps = oneTap ? std::vector<double>{1} :
        std::vector<double>{.125, .25, .375, .125, .125};
      Config cfg{rate, 2, 513, {{100000000, 4, 0, taps},
        {100001000, 4, double(rate / (4 * inverse)), taps}}};
      checkPlan(cfg);
    }
  // More than two 8 MiB forward batches reuse one plan at different
  // launch offsets in the same command buffer. One tap keeps the oracle cheap.
  checkPlan({30720000, 2, 1100001, {{509000000, 5, -6000000, {1.0}}}});
  // Non-power-of-two forward transforms with short batched native inverses.
  // Include incomplete workgroups and consecutive history-dependent calls.
  for (uint32_t phases : {24u, 40u})
  {
    const auto taps = designFilter(30720000, 6144000, 6000000, phases);
    // Single-channel tails exercise incomplete FFT groups and raw padding.
    checkPlan({30720000, 1, 9301, {{509000000, 5, -6000000, taps}}});
    checkPlan({30720000, 2, 9301, {{509000000, 5, -6000000, taps}, {515000000, 5, 0, taps}}});
  }
}
#endif

void exactOutputs(bool folded, uint32_t fft, uint32_t overlap, uint32_t blockBatch,
  uint32_t samples, uint64_t firstSample, uint32_t channels, const std::vector<uint32_t>& rates)
{
  const uint32_t hop = fft - overlap;
  const uint32_t inverse = folded ? fft / rates[0] : fft;
  const uint32_t blocks = (samples + hop - 1) / hop;
  std::vector<LaneDispatch> lanes;
  uint32_t outputs = 0;
  for (uint32_t rate : rates)
  {
    const uint32_t first = uint32_t((rate - firstSample % rate) % rate);
    const uint32_t count = first < samples ? 1 + (samples - first - 1) / rate : 0;
    LaneDispatch lane{};
    lane.outputOffset = outputs;
    lane.outputSamples = count;
    lane.firstRemainder = first;
    lane.decimation = rate;
    lanes.push_back(lane);
    outputs += count * channels;
    require(!folded || (rate == rates[0] && fft % rate == 0 && overlap % rate == 0),
      "Invalid folded fixture");
  }
  // Guards expose workgroup tail writes even when the logical output is empty.
  const std::complex<float> poison{-987654, -765432};
  Samples oracle(outputs + 17, poison), compact = oracle;
#ifdef VECTORWARP_TEST_GATHER_VULKAN
  Samples shader = oracle;
#endif
  std::vector<uint32_t> writes(outputs);
  Accounting accounting;
  for (uint32_t firstBlock = 0; firstBlock < blocks; firstBlock += blockBatch)
  {
    const uint32_t active = std::min(blockBatch, blocks - firstBlock);
    Samples work(rates.size() * channels * blockBatch * inverse);
    for (uint32_t i = 0; i < work.size(); ++i)
      work[i] = {float(1 + i + firstBlock * work.size()), (i & 1) ? -0.0f : -float(i + 1)};
    accounting.batch(outputs);
    // Original full-bank ownership oracle, with independent nested traversal.
    for (uint32_t lane = 0; lane < lanes.size(); ++lane)
      for (uint32_t channel = 0; channel < channels; ++channel)
        for (uint32_t output = 0; output < lanes[lane].outputSamples; ++output)
        {
          const auto& a = lanes[lane];
          const uint32_t sample = a.firstRemainder + output * a.decimation;
          if (sample / hop < firstBlock || sample / hop >= firstBlock + active) continue;
          uint32_t index = overlap + sample % hop;
          if (folded)
          {
            const auto phase = a.firstRemainder ? a.firstRemainder : a.decimation;
            index = (index + fft - phase) % fft / a.decimation;
          }
          require(index < inverse, "Oracle inverse index escaped FFT");
          const uint32_t batch = (lane * channels + channel) * blockBatch + sample / hop - firstBlock;
          const uint32_t destination = a.outputOffset + channel * a.outputSamples + output;
          oracle[destination] = work[batch * inverse + index];
        }
    std::vector<GatherPush> dispatches;
    for (uint32_t lane = 0; lane < lanes.size(); ++lane)
    {
      const auto& a = lanes[lane];
      const auto push = prepareGather(a, lane, channels, fft, overlap, blockBatch,
        firstBlock, active, folded);
      accounting.gather(push.samples, channels);
      if (!push.samples) continue;
      dispatches.push_back(push);
      const auto capacity = a.outputSamples + 3, head = capacity - 2;
      const auto ring = prepareGather(a, lane, channels, fft, overlap, blockBatch,
        firstBlock, active, folded, capacity, head);
      Samples circular(capacity * channels + 17, poison), expected = circular;
      for (uint32_t channel = 0; channel < channels; ++channel)
        for (uint32_t i = 0; i < roundedInvocations(push.samples); ++i)
        {
          if (i >= push.samples) continue;
          const auto pos = push.first + i * push.step;
          const auto block = pos / push.hop;
          auto source = push.sourceBase + channel * push.sourceStride + pos + block * push.discarded;
          if (push.circularPrevious) source = pos == block * push.hop ? source + push.hop - 1 : source - 1;
          const auto destination = push.destinationBase + channel * push.destinationStride + i;
          require(destination < outputs && source < work.size(), "Gather index out of bounds");
          ++writes[destination];
          compact[destination] = work[source];
          auto dst = ring.destinationBase + i;
          if (dst >= ring.ringCapacity) dst -= ring.ringCapacity;
          dst += channel * ring.destinationStride;
          require(dst < capacity * channels, "Ring index out of bounds");
          circular[dst] = work[source];
        }
      for (uint32_t channel = 0; channel < channels; ++channel)
        for (uint32_t k = 0; k < a.outputSamples; ++k)
        {
          const auto block = (a.firstRemainder + k * a.decimation) / hop;
          if (block >= firstBlock && block < firstBlock + active)
            expected[channel * capacity + (head + k) % capacity] =
              oracle[a.outputOffset + channel * a.outputSamples + k];
        }
      require(!std::memcmp(circular.data(), expected.data(), expected.size() * sizeof(poison)),
        "Wrapped gather differs from independent oracle");
#ifdef VECTORWARP_TEST_GATHER_VULKAN
      std::fill(circular.begin(), circular.end(), poison);
      shaderRunner->run(channels, work, {ring}, circular);
      require(!std::memcmp(circular.data(), expected.data(), expected.size() * sizeof(poison)),
        "Wrapped shader differs from independent oracle");
#endif
    }
    require(std::memcmp(compact.data(), oracle.data(), oracle.size() * sizeof(oracle[0])) == 0,
      "Compacted outputs differ bitwise from full-bank CPU oracle");
#ifdef VECTORWARP_TEST_GATHER_VULKAN
    shaderRunner->run(channels, work, dispatches, shader);
    require(std::memcmp(shader.data(), oracle.data(), oracle.size() * sizeof(oracle[0])) == 0,
      "Production gather GLSL differs bitwise from full-bank CPU oracle");
#endif
  }
  require(accounting.logical == outputs, "Compacted invocation sum differs from output elements");
  for (const auto count : writes) require(count == 1, "Output written zero or multiple times");
  if (blocks && blocks <= blockBatch)
    require(accounting.logical == accounting.oldLogical, "One-batch logical workload changed");
}

void exactMatrix()
{
  LaneDispatch lane{};
  lane.decimation = 4;
  bool rejected = false;
  try { (void)prepareGather(lane, 0, 1, 64, 0, 0, 0, 0, true); }
  catch (const std::invalid_argument&) { rejected = true; }
  require(rejected, "Zero storage pitch should be rejected");
  for (uint64_t first : {UINT64_C(0), UINT64_C(1), UINT64_C(4), (UINT64_C(1) << 54) + 3})
    for (uint32_t count : {0u, 1u, 24u, 25u, 26u, 127u, 251u})
    {
      exactOutputs(true, 64, 0, 3, count, first, 2, {4, 4});
      exactOutputs(false, 31, 6, 3, count, first, 3, {1, 3, 5, 7});
      exactOutputs(true, 48, 12, 3, count, first, 3, {3, 3, 3});
      exactOutputs(true, 80, 20, 3, count, first, 3, {5, 5, 5});
      exactOutputs(true, 64, 16, 3, count, first, 3, {4, 4, 4});
    }
  exactOutputs(true, 1024, 64, 2, 4861, 0, 2, {4, 4});
  exactOutputs(false, 31, 6, 1, 137, 23, maxChannels,
    {1, 2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37, 41, 43, 47});
  exactOutputs(false, 31, 6, 32, 137, 23, 1, {1, 3, 5}); // Same outputs, one FFT batch.
  for (uint32_t count : {74u, 75u, 76u})
    exactOutputs(false, 31, 6, 3, count, 7, 2, {1, 3, 5, 7});
  for (uint32_t count : {107u, 108u, 109u})
    exactOutputs(true, 48, 12, 3, count, 0, 2, {3, 3, 3});
  for (uint32_t count : {179u, 180u, 181u})
    exactOutputs(true, 80, 20, 3, count, 4, 2, {5, 5, 5});
}

void replayAccounting()
{
  constexpr uint32_t samples = 12288000, hop = 4608, blockBatch = 234;
  constexpr uint32_t channels = 2, blocks = (samples + hop - 1) / hop;
  // Representative Plan metadata for the audited 24.576-MS/s, three-lane,
  // D4 replay. Identity filters suffice: gather ownership is tap-independent.
  Plan plan({24576000, channels, samples, {
    {509000000, 4, -9000000, {1}},
    {515000000, 4, -3000000, {1}},
    {527000000, 4, 9000000, {1}}}});
  for (uint64_t first : {UINT64_C(0), UINT64_C(1), (UINT64_C(1) << 54) + 3})
  {
    const auto dispatch = plan.prepare(first, samples);
    Accounting accounting;
    for (uint32_t block = 0; block < blocks; block += blockBatch)
    {
      accounting.batch(dispatch.outputElements);
      for (const auto& lane : dispatch.lanes)
      {
        const auto range = gatherRange(lane, block, std::min(blockBatch, blocks - block), hop);
        accounting.gather(range.outputSamples, channels);
      }
    }
    require(blocks == 2667 && accounting.oldDispatches == 12 && accounting.dispatches == 36,
      "Audited replay batch/dispatch geometry changed");
    require(dispatch.outputElements == 18432000 && accounting.logical == dispatch.outputElements,
      "Replay compact dispatch does not exactly partition outputs");
    require(accounting.oldLogical == 221184000 && accounting.oldRounded == 301985280,
      "Old replay 2-D grid accounting differs");
    require(accounting.rounded == 18432000, "Replay compact grid accounting differs");
    require(accounting.rounded - accounting.logical < 128 * accounting.dispatches * channels,
      "Lane workgroup padding exceeds one tail group per channel and dispatch");
    std::cout << "replay_first=" << first
      << " old_logical=" << accounting.oldLogical << " logical=" << accounting.logical
      << " old_rounded=" << accounting.oldRounded << " rounded=" << accounting.rounded
      << " old_dispatches=" << accounting.oldDispatches << " dispatches=" << accounting.dispatches << '\n';
  }
}
} // namespace

int main(int argc, char** argv) try
{
#ifdef VECTORWARP_TEST_GATHER_VULKAN
  require(argc == 2, "Expected --software or --packed-physical");
  const std::string mode=argv[1];
  if(mode=="--packed-physical"){
    const char* opt=std::getenv("VW_OPT_PACKED");
    require(opt&&std::strcmp(opt,"1")==0,"Packed qualification requires VW_OPT_PACKED=1");
    auto instance = std::make_shared<blah2::Instance>();
    const auto devices=blah2::enumerate(*instance);
    const char* device=std::getenv("BLAH2_GPU_DEVICE");
    const auto selected=std::find_if(devices.begin(),devices.end(),[&](const auto& candidate){
      return !device||candidate.info.id==device;
    });
    require(selected!=devices.end(),"Requested physical Vulkan device unavailable");
    std::cout<<"device="<<selected->info.name<<" id="<<selected->info.id<<'\n';
    auto context=std::make_shared<blah2::Context>(instance,*selected,blah2::Context::Arithmetic::fp32);
    blah2::wideband_stage::PackedSc16Qualification::run(context);
    return 0;
  }
  require(mode=="--software","Expected --software or --packed-physical");
  auto instance = std::make_shared<blah2::Instance>();
  auto candidate = softwareCandidate(*instance);
  auto context = std::make_shared<blah2::Context>(instance, candidate, blah2::Context::Arithmetic::fp32);
  transformOracle(context);
  ShaderRunner runner(*context);
  shaderRunner = &runner;
#else
  (void)argv;
  require(argc == 1, "CPU gather contract takes no arguments");
#endif
  intervalOracle();
  exactMatrix();
  replayAccounting();
  std::cout << "PASS wideband gather exact-output checks=" << checks << '\n';
  return 0;
}
catch (const std::exception& error)
{
  std::cerr << "FAIL wideband gather: " << error.what() << '\n';
  return 1;
}
