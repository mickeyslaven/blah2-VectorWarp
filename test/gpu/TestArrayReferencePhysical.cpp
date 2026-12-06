// Opt-in tiny physical Vulkan test of the actual resident reference shaders.
// No capture, radar, FFT plans, service access or software-device fallback.
#include "../../core/VulkanBackend.private.cpp"
#include "process/ambiguity/GpuResidentProof.h"
#include "process/conditioning/ArrayReferenceSynthesizer.h"
#include <random>
#include "ResidentAtscPilotFixture.h"

namespace {
void require(bool condition, const char* reason) {
  if (!condition) throw std::runtime_error(reason);
}
void checkStrictWorkspace(blah2::Context& context) {
  using namespace blah2;
  GpuGeometry geometry{};
  geometry.clutterSamples=256;geometry.clutterBins=4;geometry.channels=2;
  ClutterPipeline clutter(context,geometry,false,false,true,true);
  const auto local=VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  Buffer input(context,uint64_t(geometry.clutterSamples)*geometry.channels*16,local);
  ReferenceSpectrumConfig config;
  config.mode=ReferenceMode::capturedDedicated;config.referenceChannels={0};config.pilotAnchor=0;
  config.epoch=1;
  gpu_reference::Stage reference(context,config,geometry.clutterSamples,geometry.channels,6144000,
    clutter.borrowedReference(),clutter.borrowedWork(),true);
  reference.bind(input);
  require(reference.frequencies().empty(),"Strict reference built an unused host spectrum frequency array");
  bool rejected=false;
  std::vector<std::complex<double>> spectrum(1);
  std::vector<double> db(1);
  ReferenceOutputs out{};
  out.spectrum=spectrum.data();
  out.spectrumDb=db.data();
  try{reference.copySpectrum(out);}catch(const std::logic_error&){rejected=true;}
  require(rejected,"Strict reference unexpectedly admitted spectrum readback");
}
void checkScaleAwareOracle() {
  const std::complex<double> expected(7458.767, -3112.25);
  const std::complex<double> actual(expected.real() + 1.875e-12, expected.imag());
  require(std::abs(actual-expected) > 1e-12,
    "High-amplitude fixture did not exceed the retired absolute tolerance");
  require(::blah2::resident::referenceOracleClose(actual, expected),
    "Scale-aware reference oracle rejected valid FP64 reduction-order error");
  require(!::blah2::resident::referenceOracleClose(
    {expected.real() + 1e-7, expected.imag()}, expected),
    "Scale-aware reference oracle accepted material reference error");
}
// Original scalar fold is a performance oracle only; it cannot enter production.
// Numerical acceptance uses a compensated long-double direct sum and the FP64
// tree's forward-error bound, including cancellation, dynamic range and tails.
void runSingleBinSpectrum(blah2::Context& context, uint32_t samples, bool performance) {
  using namespace blah2;
  using Z = std::complex<double>;
  constexpr auto host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  constexpr auto preferred = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
  Buffer metadata(context, gpu_reference::metaWords * 4, host, preferred);
  Buffer unused(context, 16, host, preferred), reference(context, uint64_t(samples) * 16, host, preferred);
  ReferenceSpectrumConfig config; config.mode = ReferenceMode::capturedDedicated;
  config.referenceChannels = {0}; config.bandwidthHz = samples;
  const auto shape = gpu_reference::validate(config, samples, 1, samples);
  const auto layout = gpu_reference::spectrumReductionLayout(samples, uint64_t(shape.chunks) * 16);
  const uint64_t workspaceBytes = uint64_t(layout.values) * 16;
  Buffer scratch(context, workspaceBytes + 32, host, preferred), phases(context, (uint64_t(samples) + 1) * 16, host, preferred);
  Buffer output(context, 512, host, preferred);
  const std::vector<Buffer*> bindings{&metadata, &unused, &reference, &scratch, &phases, &output};
  const std::string scalar = std::string(gpu_reference::common) + R"glsl(
void main(){if(indexOf()!=0u)return;vec4 value=cff_zero();
 for(uint block=0u;block<m[24];++block)value=cff_add(value,multiplyZ(readRef(block),readPhase(block)));
 value=multiplyZ(value,readPhase(m[24]));if(!finiteZ(value))reject(110u);
 writeScratch(0u,value);atomicAdd(m[8],m[24]);}
)glsl";
  Kernel baseline(context, scalar.c_str(), bindings);
  const auto sources = gpu_reference::shaderSources();
  Kernel candidate(context, sources[6].second.c_str(), bindings), readout(context, sources[7].second.c_str(), bindings);
  gpu_native::Timestamps timestamps(context);
  std::array<uint32_t, gpu_reference::metaWords> words{};
  words[16] = words[24] = samples; words[23] = words[25] = words[26] = 1;
  auto* phase = static_cast<Z*>(phases.mapped);
  const double angle = -2.0 * std::acos(-1.) * ((samples + 1) / 2);
  double baselineMs = 0, candidateMs = 0, maxCandidateMs = 0;
  long double maxErrorRatio = 0;
  for (unsigned fixture = 0; fixture < 9; ++fixture) {
    auto* values = static_cast<Z*>(reference.mapped);
    std::mt19937 generator(741 + fixture); std::uniform_real_distribution<double> noise(-1., 1.);
    for (uint32_t i = 0; i < samples; ++i) {
      const double amplitude = fixture == 2 ? 0 : fixture == 1 ? (i % 3 ? 1e-8 : 1e8) : 1.;
      values[i] = amplitude * Z(noise(generator), noise(generator));
      phase[i] = std::polar(1., angle * i / samples);
      if (fixture == 3) { // Exact products, catastrophic cancellation in serial order.
        const double pattern[] = {1e16, 1, -1e16, 1};
        values[i] = {pattern[i % 4], pattern[(i + 1) % 4]}; phase[i] = {1, 0};
      }
      if (fixture == 4) values[i] = std::conj(phase[i]); // Selected-bin tone.
      if (fixture == 5) values[i] *= 1e-24; // Underflow-safe diagnostic floor (FP32+FF range).
      if (fixture == 6) values[i] *= 1e16; // Finite large products and scale-safe dB (FP32+FF range).
      if (fixture == 7) values[i] = {0, 0};
    }
    if (fixture == 7) values[samples - 1] = {double(samples), -double(samples)}; // Tail impulse.
    if (fixture == 8) values[samples / 2] = {std::numeric_limits<double>::quiet_NaN(), 0};
    phase[samples] = {1, 0}; phases.flush(0, phases.bytes);
    reference.flush(0, reference.bytes);
    const std::vector<Z> unchanged(values, values + samples);
    long double real = 0, imaginary = 0, realCorrection = 0, imaginaryCorrection = 0, absoluteTerms = 0;
    const auto add = [](long double x, long double& sum, long double& correction) {
      const long double next = sum + x;
      correction += std::abs(sum) >= std::abs(x) ? (sum - next) + x : (x - next) + sum;
      sum = next;
    };
    if (fixture != 8) for (uint32_t i = 0; i < samples; ++i) {
      const long double ar = values[i].real(), ai = values[i].imag(), br = phase[i].real(), bi = phase[i].imag();
      add(ar * br - ai * bi, real, realCorrection); add(ar * bi + ai * br, imaginary, imaginaryCorrection);
      absoluteTerms += std::abs(ar * br) + std::abs(ai * bi) + std::abs(ar * bi) + std::abs(ai * br);
    }
    real = (real + realCorrection) / samples; imaginary = (imaginary + imaginaryCorrection) / samples;
    const long double ku = (7 * layout.passes + 6) * std::ldexp(1.0L, -44);
    const long double bound = (ku / (1 - ku)) * absoluteTerms / samples +
      64 * static_cast<long double>(std::numeric_limits<double>::denorm_min());
    std::array<uint8_t, 24> previous{};
    // Scalar timings use the same three fixtures as the earlier benchmark.
    // Every candidate fixture runs twice to detect order/race nondeterminism.
    for (unsigned implementation = performance && fixture < 3 ? 0 : 1; implementation < 3; ++implementation) {
      std::memcpy(metadata.mapped, words.data(), sizeof(words)); metadata.flush(0, metadata.bytes);
      const Z sentinel(239, -17);
      auto* scratchValues = static_cast<Z*>(scratch.mapped);
      std::fill(scratchValues, scratchValues + layout.values + 2, sentinel); scratch.flush(0, scratch.bytes);
      gpu_reference::CommandOwner command(context); command.allocate();
      VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      check(vkBeginCommandBuffer(command.command, &begin), "single-bin spectrum record");
      barrier(command.command); timestamps.begin(command.command, 0);
      if (implementation) gpu_reference::appendSpectrum(command.command, candidate, shape, workspaceBytes);
      else baseline.append(command.command, {1, 0, 0, 0, 0});
      barrier(command.command); timestamps.end(command.command, 0);
      readout.append(command.command, {1, 0, 0, 0, 0}); barrier(command.command);
      VkMemoryBarrier read{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      read.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; read.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
      vkCmdPipelineBarrier(command.command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &read, 0, nullptr, 0, nullptr);
      check(vkEndCommandBuffer(command.command), "single-bin spectrum record");
      gpu_reference::submitAndWait(context, command.command, "single-bin spectrum parity");
      const double ms = timestamps.milliseconds(0);
      if (!implementation) baselineMs += ms;
      else { maxCandidateMs = std::max(maxCandidateMs, ms); if (fixture < 3 && implementation == 1) candidateMs += ms; }
      metadata.invalidate(0, metadata.bytes); scratch.invalidate(0, scratch.bytes); output.invalidate(0, output.bytes);
      reference.invalidate(0, reference.bytes);
      const auto* status = static_cast<const uint32_t*>(metadata.mapped);
      require(status[8] == samples && status[9] == 1, "Single-bin spectrum coverage differs");
      require(std::memcmp(status + 16, words.data() + 16, sizeof(words) - 64) == 0 &&
        std::memcmp(reference.mapped, unchanged.data(), reference.bytes) == 0,
        "Diagnostic spectrum modified reference samples or conditioning state");
      require(scratchValues[layout.values] == sentinel && scratchValues[layout.values + 1] == sentinel,
        "Spectrum reduction exceeded bounded scratch");
      if (fixture == 8) { require(status[0] == 110, "Nonfinite spectrum was not rejected"); continue; }
      require(!status[0], "Single-bin spectrum numeric rejection");
      if (!implementation) continue;
      const auto* published = static_cast<const double*>(output.mapped);
      const long double error = std::max(std::abs(published[0] - real), std::abs(published[1] - imaginary));
      require(error <= bound, "Parallel spectrum exceeded its FP64 forward-error bound");
      if (bound > 0) maxErrorRatio = std::max(maxErrorRatio, error / bound);
      const double magnitude = std::hypot(published[0], published[1]);
      const double expectedDb = magnitude <= 1e-15 ? -300 : 20 * std::log10(magnitude);
      require(std::abs(published[2] - expectedDb) < 2e-10, "Spectrum dB publication differs");
      if (fixture == 2) require(published[0] == 0 && published[1] == 0 && published[2] == -300,
        "Zero spectrum lost its diagnostic floor");
      std::array<uint8_t, 24> actual{}; std::memcpy(actual.data(), output.mapped, actual.size());
      if (implementation == 1) previous = actual;
      else require(actual == previous, "Parallel spectrum is not bit-repeatable");
    }
  }
  std::cout << "PASS single_bin_spectrum samples=" << samples << " repeatable=1 unchanged_reference=1 shared_bytes=2048"
    << " partials=" << layout.partials << " passes=" << layout.passes << " scratch_bytes=" << workspaceBytes
    << " max_error_bound_ratio=" << double(maxErrorRatio) << " scalar_gpu_ms=" << baselineMs
    << " parallel_gpu_ms=" << candidateMs << " max_dispatch_sequence_ms=" << maxCandidateMs << '\n';
  // Explicit guarded performance job only: tenfold improvement and an absolute
  // 50 ms stage budget leave 90% of the 500 ms CPI for the radar stages.
  if (performance) require(candidateMs < .1 * baselineMs && maxCandidateMs < 50,
    "Single-bin spectrum failed its paired GPU performance bound");
}
void run(blah2::Context& context, uint32_t samples, uint32_t channels) {
  using namespace blah2;
  using Z = std::complex<double>;
  constexpr auto host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  constexpr auto preferred = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
    VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
  const uint32_t stride = std::max(1u, samples / 64);
  const uint32_t observations = 1 + (samples - 1) / stride;
  const uint32_t tile = 32, tiles = 1 + (observations - 1) / tile;
  Buffer metadata(context, gpu_reference::metaWords * 4, host, preferred);
  Buffer raw(context, uint64_t(samples) * channels * 16, host, preferred);
  Buffer reference(context, uint64_t(samples) * 16, host, preferred);
  Buffer scratch(context, std::max(uint64_t(samples),
    uint64_t(channels) * channels * tiles) * 16, host, preferred);
  Buffer phases(context, 16, host, preferred), output(context, 512, host, preferred);
  const auto sources = gpu_reference::shaderSources();
  std::vector<std::unique_ptr<Kernel>> kernels;
  for (const unsigned i : {0U, 1U, 2U, 3U, 4U, 5U, 8U})
    kernels.push_back(std::make_unique<Kernel>(context, sources[i].second.c_str(),
      std::vector<Buffer*>{&metadata, &raw, &reference, &scratch, &phases, &output}));
  const auto pilotSource=std::string(gpu_reference::common)+gpu_reference::anchorPilotBody;
  Kernel pilot(context,pilotSource.c_str(),std::vector<Buffer*>{&metadata,&raw,&reference,&scratch,&phases,&output});
  std::array<uint32_t, gpu_reference::metaWords> words{};
  words[16] = samples; words[17] = channels; words[18] = channels;
  words[19] = 1; words[20] = 64; words[21] = 10; words[22] = 12;
  words[27] = stride; words[28] = observations; words[29] = 1 + (samples - 1) / 32;
  for (uint32_t c = 0; c < channels; ++c) words[32 + c] = c;
  const double smoothing = .8, loading = .001;
  std::memcpy(words.data() + 448, &smoothing, 8);
  std::memcpy(words.data() + 450, &loading, 8);
  std::memcpy(metadata.mapped, words.data(), sizeof(words));
  metadata.flush(0, metadata.bytes);
  gpu_reference::CommandOwner command(context);
  command.allocate();
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  check(vkBeginCommandBuffer(command.command, &begin), "reference test record");
  vkCmdFillBuffer(command.command, metadata.handle, 0, 64, 0);
  VkBufferCopy copy{128 * 4, 64 * 4, 52 * 4};
  vkCmdCopyBuffer(command.command, metadata.handle, metadata.handle, 1, &copy);
  barrier(command.command);
  kernels[0]->append(command.command, {1, 0, 0, 0, 0}); barrier(command.command);
  kernels[1]->append(command.command, {channels * channels * tiles, 0, tile, tiles, 0}); barrier(command.command);
  kernels[1]->append(command.command, {channels * channels, 1, tile, tiles, 0}); barrier(command.command);
  kernels[2]->append(command.command, {1, 0, 0, 0, 0}); barrier(command.command);
  kernels[3]->append(command.command, {samples, 0, 0, 0, 0}); barrier(command.command);
  kernels[4]->append(command.command, {1, 0, 0, 0, 0}); barrier(command.command);
  kernels[5]->append(command.command, {samples, 0, 0, 0, 0}); barrier(command.command);
  pilot.append(command.command,{128,channels-1,0,0,0}); barrier(command.command);
  kernels[6]->append(command.command, {52, 0, 0, 0, 0}); barrier(command.command);
  VkMemoryBarrier read{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  read.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
  read.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
  vkCmdPipelineBarrier(command.command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
    VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &read, 0, nullptr, 0, nullptr);
  check(vkEndCommandBuffer(command.command), "reference test record");
  ArrayReferenceSynthesizer::Config config;
  config.analysisSamples = 64;
  ArrayReferenceSynthesizer cpu(config);
  std::vector<std::unique_ptr<IqData>> storage;
  std::vector<IqData*> inputs;
  for (uint32_t c = 0; c < channels; ++c) {
    storage.push_back(std::make_unique<IqData>(samples));
    inputs.push_back(storage.back().get());
  }
  std::mt19937 generator(42);
  std::uniform_real_distribution<double> noise(-.01, .01);
  double maxError = 0;
  for (uint32_t frame = 0; frame < 19; ++frame) {
    const bool scaled = frame >= 16;
    const double inputScale = frame == 17 ? 1e-7 : frame == 18 ? 1e-8 : 1;
    if (scaled) {
      cpu.reset();
      // Each amplitude starts without retained weights: parity must exercise
      // low-energy covariance iteration, not reuse a unit-scale eigenvector.
      std::fill(words.begin() + 64, words.begin() + 180, 0);
      std::memcpy(metadata.mapped, words.data(), sizeof(words));
      metadata.flush(0, metadata.bytes);
    }
    auto* rawValues = static_cast<Z*>(raw.mapped);
    for (uint32_t c = 0; c < channels; ++c) {
      auto& values = inputs[c]->resize_for_write(samples);
      for (uint32_t n = 0; n < samples; ++n) {
        const double phase = frame == 2 ? 0 : 2 * std::acos(-1.) * c / channels;
        const double amplitude = frame == 3 ? 0 : frame == 1 ? 2 : 1;
        values[n] = amplitude * std::polar(1.0, phase + .021 * n);
        if (frame >= 5) values[n] += Z(noise(generator), noise(generator));
        if (frame >= 12 && channels >= 3)
          values[n] = c == 0 ? std::sqrt(.9) * (n % 2 ? -1.0 : 1.0) :
            1.0 / std::sqrt(double(channels - 1));
        if (scaled) values[n] = std::polar(inputScale, .3*c + .02*n);
        rawValues[size_t(c) * samples + n] = values[n];
      }
    }
    raw.flush(0, raw.bytes);
    const auto expected = cpu.process(inputs);
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1; submit.pCommandBuffers = &command.command;
    check(vkQueueSubmit(context.queue, 1, &submit, context.fence), "reference test submit");
    check(vkWaitForFences(context.device, 1, &context.fence, VK_TRUE,
      UINT64_C(10000000000)), "reference test fence");
    check(vkResetFences(context.device, 1, &context.fence), "reference test fence reset");
    metadata.invalidate(0, metadata.bytes); reference.invalidate(0, reference.bytes);
    std::memcpy(words.data(), metadata.mapped, sizeof(words));
    require(words[0] == 0, "Device reference numeric rejection");
    require(words[4] == (words[1] ? config.powerIterations * channels : 0),
      "Device reference seed/iteration coverage differs");
    const auto* actual = static_cast<const Z*>(reference.mapped);
    const auto oracle=ArrayReferenceSynthesizer::direct_path_anchor_pilot(IqSampleView{actual,samples},
      IqSampleView{rawValues+(channels-1)*samples,samples});
    require(words[452]==0x504c5431 && words[454]==channels-1 && bool(words[453]&1u)==bool(oracle),
      "GPU direct source pilot physical channel or validity differs");
    if(oracle) {
      std::array<double,2> z; std::memcpy(z.data(),words.data()+456,16);
      require(std::abs(Z(z[0],z[1])-*oracle)<=1e-12,"GPU direct source pilot differs from ordered host oracle");
    }
    std::array<double,2> weight,gauge;
    std::memcpy(weight.data(),words.data()+72,16); std::memcpy(gauge.data(),words.data()+460,16);
    const Z anchor{weight[0],weight[1]}; const double norm=std::abs(anchor);
    require(bool(words[453]&2u)==(words[68] && norm>1e-12),"GPU selected reference gauge validity differs");
    if(words[453]&2u) require(std::abs(Z(gauge[0],gauge[1])-anchor/norm)<=1e-12,"GPU selected reference gauge differs");
    for (uint32_t n = 0; n < samples; ++n) {
      const double error = std::abs(actual[n] - expected->view_data()[n]);
      maxError = std::max(maxError, error);
      require(::blah2::resident::referenceOracleClose(actual[n], expected->view_data()[n]),
        "Resident reference oracle rejected frame");
    }
    const auto& metrics = cpu.get_metrics();
    if (scaled) {
      require(!metrics.fallback, "Amplitude scaling changed the reference beam");
      require(std::abs(metrics.coherentGainDb - 10*std::log10(double(channels))) < 1e-10,
        "Amplitude scaling lost physical coherent gain");
      for (uint32_t n = 0; n < samples; ++n)
        require(std::abs(std::abs(actual[n])/inputScale - std::sqrt(double(channels))) < 1e-10,
          "Resident low-energy reference lost coherent amplitude");
    }
    require(words[130] == metrics.updates && words[131] == 0 && words[132] == channels,
      "Resident reference counters differ");
    for (uint32_t c = 0; c < channels; ++c) {
      Z weight; std::memcpy(static_cast<void*>(&weight), words.data() + 136 + 4 * c, 16);
      require(std::abs(weight - metrics.weights[c]) <= 1e-12,
        "Resident reference weight oracle rejected frame");
    }
    double fraction, gain, scale;
    std::memcpy(&fraction, words.data() + 168, 8);
    std::memcpy(&gain, words.data() + 170, 8);
    std::memcpy(&scale, words.data() + 172, 8);
    require(std::abs(fraction - metrics.coherentFraction) <= 1e-12 &&
      std::abs(gain - metrics.coherentGainDb) <= 1e-10,
      "Resident reference metric oracle rejected frame");
    require(scale == 1, "Per-CPI normalization returned");
  }
  std::cout << "PASS physical reference channels=" << channels << " samples="
    << samples << " frames=19 max_error=" << maxError << '\n';
}
}
int main() {
  try {
    checkScaleAwareOracle();
    auto instance = std::make_shared<blah2::Instance>();
    const auto candidates = blah2::enumerate(*instance);
    require(!candidates.empty(), "No physical Vulkan device available");
    auto selected = candidates.begin();
    if (const char* id = std::getenv("VECTORWARP_REFERENCE_TEST_DEVICE")) {
      selected = std::find_if(candidates.begin(), candidates.end(),
        [&](const auto& candidate) { return candidate.info.id == id; });
      require(selected != candidates.end(), "Requested physical test device is absent");
    }
    std::cout << "device=" << selected->info.name << " id=" << selected->info.id << std::endl;
    blah2::Context context(instance, *selected);
    checkStrictWorkspace(context);
    atsc_pilot_fixture::run(context);
    for (const uint32_t samples : {8U, 64U, 127U, 128U, 129U, 257U, 16384U, 16385U}) runSingleBinSpectrum(context, samples, false);
    if (const char* performance = std::getenv("VECTORWARP_REFERENCE_TEST_PERF")) {
      require(std::string(performance) == "1", "Reference performance test flag must be 1");
      runSingleBinSpectrum(context, 1200000, true);
    }
    for (const uint32_t samples : {64U, 257U})
      for (const uint32_t channels : {2U, 3U, 5U, 8U}) run(context, samples, channels);
    std::cout << "COMPLETE physical_reference_parity fixtures=8 frames=152 tolerance=1e-12\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "FAIL physical reference: " << error.what() << '\n'; return 1;
  }
}
