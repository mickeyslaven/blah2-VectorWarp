// Explicit software Vulkan parity or opt-in physical qualification. Software
// mode never selects a physical GPU; physical mode never accepts a CPU device.
#include "process/fusion/CoherentBeamBank.h"
#include "process/ambiguity/BearingSteering.h"
#include "process/ambiguity/ResidentFusionWeights.h"
#include "../../src/process/ambiguity/VulkanBackend.cpp"
namespace blah2 {namespace {
#include "../../core/ResidentBeamCalibration.private.h"
}}
#include "ResidentBeamCalibrationFixture.h"
#include "ResidentRankEligibilityFixture.h"
#include "process/integration/CoherentPathEvidence.h"
#include "process/detection/CfarDetector1D.h"
#include "process/detection/Interpolate.h"
#include <map>
#include <random>

namespace blah2::integration {
struct CoherentReductionTestAccess {
  static std::array<CoherentPathEvidence::Bank, 3> spatialGpu(CoherentPathEvidence& engine,
      const Map<std::complex<double>>& map, uint64_t epoch, uint64_t sequence, uint64_t firstSample,
      uint32_t sampleRateHz, const std::vector<uint32_t>* beams, uint64_t endSample,
      const CoherentPathEvidence::SpatialInput* spatial, const TemporalEvidence::Result* guide) {
    return engine.processImpl(map, epoch, sequence, firstSample, sampleRateHz, beams,
      endSample, nullptr, nullptr, spatial, guide, false);
  }
};
}
namespace {
using Reduction = blah2::integration::CoherentReduction;
void require(bool condition, const char* reason) { if (!condition) throw std::runtime_error(reason); }
std::map<VkDeviceMemory, uint64_t> allocationSnapshot() {
  std::lock_guard<std::mutex> lock(allocationsMutex);
  std::map<VkDeviceMemory, uint64_t> result;
  for (const auto& device : deviceAllocations)
    for (const auto& allocation : device.second.allocations)
      result.emplace(allocation.first, allocation.second.bytes);
  return result;
}
blah2::Candidate software(blah2::Instance& instance) {
  uint32_t count = 0; blah2::check(vkEnumeratePhysicalDevices(instance.handle, &count, nullptr), "software count");
  std::vector<VkPhysicalDevice> devices(count);
  blah2::check(vkEnumeratePhysicalDevices(instance.handle, &count, devices.data()), "software enumeration");
  for (const auto device : devices) {
    blah2::Candidate candidate{}; candidate.physical = device;
    vkGetPhysicalDeviceProperties(device, &candidate.properties);
    if (candidate.properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) continue;
    candidate.info = {"test-only-software", candidate.properties.deviceName, UINT64_C(1) << 30};
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, nullptr); std::vector<VkQueueFamilyProperties> queues(count);
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, queues.data());
    for (uint32_t q = 0; q < count; ++q) if (queues[q].queueCount && (queues[q].queueFlags & VK_QUEUE_COMPUTE_BIT)) {
      candidate.queue = q; return candidate;
    }
  }
  throw std::runtime_error("--software requires CPU Vulkan; physical devices forbidden");
}
// Independent FFTW oracle, matching the production zero-padded transform and
// first-wins comparisons. Arbitrary residual tables have a separate direct
// scalar oracle because their coefficients need not represent any transform.
std::vector<Reduction::Cell> oracle(const Reduction::Request& r, bool canonical = true) {
  std::vector<Reduction::Cell> cells(uint64_t(r.rows) * r.columns);
  std::vector<double> best(cells.size()); std::vector<std::complex<double>> transform(2 * r.depth);
  auto* data = reinterpret_cast<fftw_complex*>(transform.data());
  const int direction = r.phaseTrials > 1 && r.residualPhase[r.depth][1].imag() > 0 ? FFTW_FORWARD : FFTW_BACKWARD;
  auto plan = fftw_plan_dft_1d(int(transform.size()), data, data, direction, FFTW_ESTIMATE);
  require(plan, "FFTW oracle allocation failed");
  for (const auto& p : r.paths) for (uint32_t column = p.first; column < p.end; ++column) {
    const auto cell = uint64_t(p.row) * r.columns + column;
    if (!r.guidedMotion.empty()) {
      const uint32_t guide = r.guidedMotion[cell];
      if ((guide & 0x10000u) || (uint32_t(p.delayMotion) & 255u) != (guide & 255u) ||
          (uint32_t(p.dopplerMotion) & 255u) != ((guide >> 8u) & 255u)) continue;
    }
    if (r.beamCount) {
      const auto newest = r.beams[p.source[0] + int64_t(column) + p.shift[0]];
      bool compatible = newest != 0;
      for (uint32_t age = 1; age < r.depth; ++age)
        compatible = compatible && r.beams[p.source[age] + int64_t(column) + p.shift[age]] == newest;
      if (!compatible) continue;
    }
    std::array<std::complex<double>, 8> values{}; double scale = 0, power = 0;
    for (uint32_t age = 0; age < r.depth; ++age) {
      values[age] = r.samples[p.source[age] + int64_t(column) + p.shift[age]];
      scale = std::max({scale, std::abs(values[age].real()), std::abs(values[age].imag())});
    }
    if (!scale) continue;
    std::fill(transform.begin(), transform.end(), std::complex<double>{});
    for (uint32_t age = 0; age < r.depth; ++age) {
      values[age] /= scale; power += std::norm(values[age]); transform[age] = values[age] * p.phase[age];
    }
    if (canonical && r.phaseTrials > 1) fftw_execute(plan);
    double pathBest = -1, coherence = 0; uint32_t chosen = 0; std::complex<double> sum{};
    for (uint32_t trial = 0; trial < r.phaseTrials; ++trial) {
      std::complex<double> z{};
      if (canonical && r.phaseTrials > 1) {
        const int index = !trial ? 0 : trial <= r.depth ? int(trial) - int(r.depth) - 1 : int(trial) - int(r.depth);
        z = transform[(index + int(r.phaseTrials)) % int(r.phaseTrials)];
      } else for (uint32_t age = 0; age < r.depth; ++age) {
        auto value = values[age] * p.phase[age];
        if (r.phaseTrials > 1) value *= r.residualPhase[trial][age];
        z += value;
      }
      const double sumPower = std::norm(z), c = sumPower / (double(r.depth) * power);
      if (c < r.minimumCoherence || c > 1 + 1e-9 || sumPower <= pathBest) continue;
      pathBest = sumPower; sum = z; coherence = c; chosen = trial;
    }
    if (pathBest < 0) continue;
    const double amplitude = std::sqrt(pathBest / double(r.depth)) * scale;
    if (!std::isfinite(amplitude) || amplitude <= best[cell]) continue;
    best[cell] = amplitude;
    cells[cell] = {(sum / r.rootDepth) * scale, std::min(1., coherence), r.offsetsHz[chosen],
      p.whiteNoiseGain, p.delayMotion, p.dopplerMotion, true};
  }
  fftw_destroy_plan(plan);
  if (r.activeCells.empty()) return cells;
  std::vector<Reduction::Cell> compact; compact.reserve(r.activeCells.size());
  for (auto cell : r.activeCells) compact.push_back(cells[cell]);
  return compact;
}
Reduction::Request fixture(uint32_t rows, uint32_t columns, uint32_t depth, bool refine, double scale = 1, uint32_t paths = 3) {
  Reduction::Request r; r.rows = rows; r.columns = columns; r.depth = depth; r.phaseTrials = refine ? 2 * depth : 1;
  r.minimumCoherence = .01; r.rootDepth = std::sqrt(double(depth));
  for (uint32_t t = 0; t < r.phaseTrials; ++t) {
    const int index = !t ? 0 : t <= depth ? int(t) - int(depth) - 1 : int(t) - int(depth);
    r.offsetsHz[t] = index * .37;
    for (uint32_t age = 0; age < depth; ++age)
      r.residualPhase[t][age] = std::polar(1., 2 * std::acos(-1.) * double(index) * age / double(2 * depth));
  }
  std::mt19937 generator(99123); std::uniform_real_distribution<double> random(-1, 1);
  for (uint32_t row = 0; row < rows; ++row) for (uint32_t n = 0; n < paths; ++n) {
    Reduction::Path p; p.row = row; p.first = paths == 1 ? 0 : 1; p.end = columns - (paths == 1 ? 0 : 1);
    p.delayMotion = int32_t(n) - int32_t(paths / 2); p.whiteNoiseGain = 1 + .1 * n;
    for (uint32_t age = 0; age < depth; ++age) {
      p.source[age] = r.samples.size(); p.shift[age] = paths == 1 ? 0 : int32_t((age + n) % 3) - 1;
      p.phase[age] = std::polar(1., .3 * double(age + n));
      for (uint32_t c = 0; c < columns; ++c) r.samples.emplace_back(scale * random(generator), scale * random(generator));
    }
    r.paths.push_back(p);
  }
  r.validate(); return r;
}
#include "MatchedResidentParity.private.h"
void matchedFamilyCfarParity(blah2::VulkanCoherentReduction& backend) {
  namespace cf=blah2::integration::matched_cfar;
  cf::Batch batch; cf::Family family;
  family.depth=2; family.phases=4; family.width=5; family.center=2; family.training=2;
  family.lineage=5u|(2u<<8); family.bands[0]={0,5,0,0}; family.bands[1]={0,1,2,0};
  family.bands[2]={0,1,4,0}; family.root=0; family.alphas=1; family.axes=6; family.residuals=8;
  batch.pool={{std::sqrt(2.),0},{0,0},{1,0},{1,0},{1,0},{1,0},{19,100},{5,0},
    {1,0},{1,0},{1,0},{0,1},{1,0},{-1,0},{1,0},{0,-1}};
  const std::array<std::array<double,5>,2> source{{{{3,5,15,4,6}},{{1,-3,12,-2,2}}}};
  for(unsigned band=0;band<3;++band) for(unsigned age=0;age<2;++age) {
    cf::Profile p; p.rotation=8; p.source=uint32_t(batch.pool.size()); p.stride=band?1:5;
    if(band) batch.pool.emplace_back(band==1?4:6,0);
    else for(double x:source[age]) batch.pool.emplace_back(x,0);
    batch.profiles.push_back(p);
  }
  batch.families.push_back(family); batch.scratch=28; batch.outputs=4;
  require(batch.view().valid(),"Matched family fixture admission");
  batch.profiles[0].source=UINT32_MAX;
  require(!batch.view().valid(),"Matched family accepted an out-of-range source");
  batch.profiles[0].source=16;
  if(!backend.matchedFamilyAvailable()) {
    std::cout<<"matched_family_cfar=skipped capability=unavailable\n"; return;
  }
  std::vector<cf::Phase> out;
  require(backend.evaluateMatchedFamily(batch.view(),out) && out.size()==4,"Matched family GPU declined fixture");
  const auto close=[](double a,double b) { return std::abs(a-b)<=1e-12*std::max(1.,std::abs(b)); };
  for(unsigned phase=0;phase<4;++phase) {
    std::array<std::complex<double>,5> horizontal{};
    for(unsigned i=0;i<5;++i)
      horizontal[i]=(source[0][i]+source[1][i]*batch.pool[9+2*phase])/std::sqrt(2.);
    const auto& p=out[phase]; double training=0;
    for(unsigned i=0;i<5;++i) if(i!=2) training+=std::norm(horizontal[i]);
    require(p.count==4 && p.evaluated==1 && close(p.sum,training) && close(p.threshold,training/4) &&
      close(p.power,std::norm(horizontal[2])) && p.accepted==(std::norm(horizontal[2])>training/4),
      "Matched family CUT used another phase's training");
    require(close(std::abs(p.cross[1]-horizontal[1]),0) && close(std::abs(p.cross[2]-horizontal[3]),0),
      "Matched family interpolation stencil differs");
  }
  require(out[0].retained && out[0].delay>18.5 && out[0].delay<19.5 && out[0].doppler>100 &&
    !out[2].accepted,"Matched family interpolation or phase rejection differs");
  batch.families[0].bands[0]={};
  require(backend.evaluateMatchedFamily(batch.view(),out) &&
    std::all_of(out.begin(),out.end(),[](const auto& p){return !p.evaluated && !p.count && !p.retained;}),
    "Unsupported matched CUT entered evaluation");
}
void matchedRankParity(blah2::VulkanCoherentReduction& backend) {
  namespace cf=blah2::integration::matched_cfar;
  if(!backend.matchedPeakRankAvailable()) {std::cout<<"matched_peak_rank=skipped capability=unavailable\n";return;}
  constexpr uint32_t rows=5,cols=19,guard=1,train=2;
  std::vector<Reduction::Cell> cells(rows*cols);
  for(uint32_t i=0;i<cells.size();++i) {
    cells[i].valid=(i%11!=0); cells[i].amplitude={double(1+(37*i+13*i*i)%17),double(i%5)};
  }
  // Exact ties across rows/columns and missing support at the geometric edge.
  cells[12].amplitude=cells[13].amplitude={20,0};
  cf::RankRequest req;
  req.shape={rows,cols,0,14,guard,train,3,7,2,0,1};
  for(uint32_t c=0;c<cols;++c) req.axes.push_back(c);
  for(uint32_t r=0;r<rows;++r) req.axes.push_back(int(r)-2);
  for(uint32_t n=0;n<=2*train;++n) req.axes.push_back(1);
  req.maxima=reinterpret_cast<const uint32_t*>(cells.data()); req.words=cells.size()*14;
  std::vector<cf::Peak> ranked;
  const auto stronger=[](const cf::Peak& a,const cf::Peak& b){return a.ratio!=b.ratio ? a.ratio>b.ratio : a.cell<b.cell;};
  const auto power=[&](int i){return cells[i].valid ? std::norm(cells[i].amplitude) : -1.;};
  for(uint32_t r=0;r<rows;++r) {
    if(r==2) continue;
    std::vector<cf::Peak> row;
    for(uint32_t c=2;c<cols;++c) {
      const int i=int(r*cols+c); const double v=power(i);
      if(v<=0 || power(i-1)>=v || (c+1<cols && power(i+1)>v) ||
          (r && power(i-cols)>=v) || (r+1<rows && power(i+cols)>v)) continue;
      uint32_t count=0; double sum=0;
      for(int d=-3;d<=3;++d) if(std::abs(d)>1 && int(c)+d>=0 && int(c)+d<int(cols) && cells[i+d].valid) {
        sum+=power(i+d); ++count;
      }
      if(count) row.push_back({v/(sum/count),uint32_t(i),1});
    }
    std::sort(row.begin(),row.end(),stronger);
    row.resize(std::min<size_t>(row.size(),req.shape.rowLimit)); ranked.insert(ranked.end(),row.begin(),row.end());
  }
  std::sort(ranked.begin(),ranked.end(),stronger); const uint32_t total=uint32_t(ranked.size());
  ranked.resize(std::min<size_t>(ranked.size(),req.shape.keep));
  cf::Ranked out;
  require(backend.rankMatchedPeaks(req,out) && out.total==total && out.peaks.size()==ranked.size(),
    "Coherent peak counter or row cap differs");
  for(size_t i=0;i<ranked.size();++i)
    require(out.peaks[i].cell==ranked[i].cell && std::abs(out.peaks[i].ratio-ranked[i].ratio)<1e-12,
      "Coherent peak rank or ordered support differs");
  cells[0].reserved=1;
  require(!backend.rankMatchedPeaks(req,out),"Coherent nomination used an unrepaired maximum");
}
void directFirHandoff(blah2::VulkanCoherentReduction& backend) {
  constexpr uint32_t columns = 32, supported = columns - 15;
  auto host = fixture(1, columns, 2, false, 1., 1);
  host.paths[0].end = supported;
  const auto native = host.samples;
  const std::array<Reduction::DirectFirSpan, 2> spans{{{0, 0, columns, UINT32_MAX},
    {columns, columns, supported, 0}}};
  std::array<std::complex<double>, 16> weights{};
  weights[0] = {.25, .5}; weights[15] = {.125, -.25};
  for (uint32_t c = 0; c < supported; ++c)
    host.samples[columns + c] = native[columns + c] * weights[0] + native[columns + c + 15] * weights[15];
  Reduction::Request metadata = host; metadata.samples.clear();
  const Reduction::Batch batch{&metadata};
  Reduction::DirectFirInput input{33, {spans.data(), spans.size()}, {native.data(), native.size()},
    {weights.data(), weights.size()}, {2 * columns, 0, 0}};
  Reduction::validateDirectBatch(batch, input);
  const auto rejects = [&] {
    try { Reduction::validateDirectBatch(batch, input); } catch (const std::invalid_argument&) { return true; }
    return false;
  };
  metadata.paths[0].end += 1;
  require(rejects(), "Coherent direct FIR accepted path through unwritten output");
  metadata.paths[0].end -= 1; input.generation = 0;
  require(rejects(), "Coherent direct FIR accepted an unbound generation"); input.generation = 34;
  if (!backend.directFirAvailable()) {
    std::cout << "direct_fir_handoff=skipped capability=unavailable" << std::endl;
    return;
  }
  std::vector<Reduction::Cell> expected;
  require(backend.execute(host, expected) == Reduction::Status::completed, "Host FIR input control refused");
  Reduction::DirectFirStatistics receipt;
  auto results = backend.executeDirectBatch(batch, input, receipt);
  require(results.size() == 1 && results[0].status == Reduction::Status::completed &&
    results[0].values().size() == expected.size(), "Resident direct FIR output differs in shape");
  for (size_t i = 0; i < expected.size(); ++i) {
    const auto& a = results[0].values()[i]; const auto& b = expected[i];
    require(a.valid == b.valid && a.reserved == b.reserved,
      "Resident FIR did not preserve cell coverage or repair status");
    if (!a.valid) continue;
    require(a.delayMotion == b.delayMotion && a.dopplerMotion == b.dopplerMotion &&
      a.phaseOffsetHz == b.phaseOffsetHz && a.whiteNoiseGain == b.whiteNoiseGain,
      "Resident FIR changed path or phase winner");
    const double magnitude = std::max(1.0, std::max(std::abs(b.amplitude.real()), std::abs(b.amplitude.imag())));
    require(std::abs(a.amplitude.real() - b.amplitude.real()) <= magnitude * 2e-12 &&
      std::abs(a.amplitude.imag() - b.amplitude.imag()) <= magnitude * 2e-12 &&
      std::abs(a.coherence - b.coherence) <= 2e-12,
      "Resident FIR did not preserve both complex components and op1 result");
  }
  require(receipt.batches == 1 && receipt.banks == 1 && receipt.preparedSamples == columns + supported &&
    receipt.inputBytes == input.bytes() && receipt.reducedReadbackBytes == expected.size() * 32,
    "Resident direct FIR transaction receipt invalid");
  std::vector<Reduction::Cell> restored;
  require(backend.execute(host, restored) == Reduction::Status::completed && restored.size() == expected.size() &&
    !std::memcmp(expected.data(), restored.data(), restored.size() * sizeof(Reduction::Cell)),
    "Host op1 descriptors were not restored after resident FIR");
  std::cout << "direct_fir_handoff=completed batches=" << receipt.batches
    << " banks=" << receipt.banks << " prepared_samples=" << receipt.preparedSamples
    << " input_bytes=" << receipt.inputBytes << " reduced_readback_bytes=" << receipt.reducedReadbackBytes
    << std::endl;
}
void parity(blah2::VulkanCoherentReduction& backend, const Reduction::Request& r, bool canonical = true) {
  const auto expected = oracle(r, canonical); std::vector<Reduction::Cell> actual;
  require(backend.execute(r, actual) == Reduction::Status::completed, "Well-separated FP64 fixture did not complete");
  require(actual.size() == expected.size(), "Result shape differs");
  for (size_t i = 0; i < actual.size(); ++i) {
    const auto& a = actual[i]; const auto& b = expected[i];
    require(a.reserved == 0, "Separated FFTW parity fixture requested repair");
    require(a.valid == b.valid, "Cell coverage differs");
    if (!a.valid) continue;
    require(a.delayMotion == b.delayMotion && a.dopplerMotion == b.dopplerMotion &&
      a.phaseOffsetHz == b.phaseOffsetHz && a.whiteNoiseGain == b.whiteNoiseGain, "Canonical path or phase winner differs");
    const double magnitude = std::max(std::abs(b.amplitude.real()), std::abs(b.amplitude.imag()));
    require(std::abs(a.amplitude.real() - b.amplitude.real()) <= magnitude * 2e-12 &&
      std::abs(a.amplitude.imag() - b.amplitude.imag()) <= magnitude * 2e-12 &&
      std::abs(a.coherence - b.coherence) <= 2e-12, "FP64 output differs from FFTW oracle");
  }
}
void rejected(blah2::VulkanCoherentReduction& backend, const Reduction::Request& r) {
  std::vector<Reduction::Cell> output;
  require(backend.execute(r, output) == Reduction::Status::completed, "Ambiguous fixture transport failed");
  require(output.size() == r.outputCellsCount() &&
    std::all_of(output.begin(), output.end(), [](const auto& cell) { return cell.reserved == 1; }),
    "Ambiguous output did not retain its mandatory canonical repair flag");
}
void exactBoundaries(blah2::VulkanCoherentReduction& backend) {
  for (uint32_t depth : {2u, 4u, 8u}) for (bool refine : {false, true}) {
    for (double minimum : {0., .01, .6, .99, 1.}) {
      auto request = fixture(5, 37, depth, refine); request.minimumCoherence = minimum;
      parity(backend, request);
      // Beam rejection, a motion guide, and compact output all compose with
      // the FFT; depth-eight trial 15 must not overwrite their metadata.
      request.beamCount = 3; request.beams.assign(request.samples.size(), 2);
      request.guidedMotion.resize(uint64_t(request.rows) * request.columns);
      for (uint32_t i = 0; i < request.guidedMotion.size(); ++i) {
        request.guidedMotion[i] = i % 7 == 0 ? 0x10000u : uint32_t(int(i % 3) - 1) & 255u;
        if (i % 2) request.activeCells.push_back(i);
      }
      for (size_t i = 0; i < request.beams.size(); i += 11) request.beams[i] = 0;
      parity(backend, request);
    }
    for (double scale : {1e-280, std::ldexp(1., -61), std::ldexp(1., -58),
        std::ldexp(1., 58), std::ldexp(1., 61), 1e280})
      parity(backend, fixture(3, 19, depth, refine, scale));
    // Arbitrary finite rotations are legal in the backend request. Their
    // path magnitude does not change whether the residual bank is canonical.
    auto nonunit = fixture(3, 19, depth, refine);
    nonunit.paths[0].phase[0] *= .2;
    parity(backend, nonunit);
    if (refine) {
      nonunit = fixture(3, 19, depth, refine);
      nonunit.residualPhase[0][0] *= .2;
      parity(backend, nonunit, false);
      // Unit magnitude alone is insufficient: shifted phase, trial order,
      // or a last-trial coefficient must also retain the direct fallback.
      auto shifted = fixture(3, 19, depth, true);
      shifted.residualPhase[depth][1] *= std::polar(1., .17);
      parity(backend, shifted, false);
      shifted = fixture(3, 19, depth, true);
      std::swap(shifted.residualPhase[1], shifted.residualPhase[2]);
      parity(backend, shifted, false);
      shifted = fixture(3, 19, depth, true);
      shifted.residualPhase[2 * depth - 1][depth - 1] *= std::polar(1., -.23);
      parity(backend, shifted, false);
    }
  }
  // These near-boundary fixtures are separated by the FP64 decision margin.
  for (double distance : {-1e-5, -1e-7, 1e-7, 1e-5}) {
    auto threshold = fixture(1, 1, 2, false, 1, 1);
    threshold.minimumCoherence = oracle(threshold).front().coherence + distance;
    parity(backend, threshold);
    auto phase = fixture(1, 1, 2, true, 1, 1);
    phase.paths[0].phase.fill({1, 0});
    phase.samples = {{1, 0}, std::polar(1., std::acos(-1.) / 4 + distance)};
    parity(backend, phase);
    auto paths = fixture(1, 1, 2, false, 1, 1);
    auto second = paths.paths.front(); second.delayMotion += 1;
    const auto first = paths.samples;
    for (uint32_t age = 0; age < paths.depth; ++age) {
      second.source[age] = paths.samples.size(); paths.samples.push_back(first[age] * (1 + distance));
    }
    paths.paths.push_back(second); parity(backend, paths);
  }
}
void transformBinsAndTies(blah2::VulkanCoherentReduction& backend) {
  for (uint32_t depth : {2u, 4u, 8u}) for (int direction : {-1, 1}) {
    auto tone = fixture(1, 1, depth, true, 1, 1);
    tone.minimumCoherence = .8; tone.paths[0].phase.fill({1, 0});
    if (direction < 0)
      for (auto& trial : tone.residualPhase) for (auto& phase : trial) phase = std::conj(phase);
    for (uint32_t trial = 0; trial < tone.phaseTrials; ++trial) {
      const int index = !trial ? 0 : trial <= depth ? int(trial) - int(depth) - 1 : int(trial) - int(depth);
      for (uint32_t age = 0; age < depth; ++age)
        tone.samples[age] = std::polar(1., -direction * 2 * std::acos(-1.) * double(index) * age / double(2 * depth));
      const auto expected = oracle(tone);
      require(expected[0].valid && expected[0].phaseOffsetHz == tone.offsetsHz[trial], "Tone fixture did not isolate its requested FFT bin");
      parity(backend, tone);
    }
    // Exact ties and ULP-separated half-bin ties must request canonical CPU
    // repair in both directions, including the length-sixteen transform.
    auto tie = tone; tie.minimumCoherence = .01;
    std::fill(tie.samples.begin(), tie.samples.end(), std::complex<double>{});
    tie.samples[0] = {1, 0}; rejected(backend, tie);
    tie.minimumCoherence = .6;
    for (double delta : {0., 8 * std::numeric_limits<double>::epsilon()}) {
      for (uint32_t age = 0; age < depth; ++age)
        tie.samples[age] = std::polar(1., -direction * (std::acos(-1.) / double(2 * depth) + delta) * age);
      rejected(backend, tie);
    }
    auto pathTie = fixture(1, 3, depth, true, 1, 1);
    if (direction < 0)
      for (auto& trial : pathTie.residualPhase) for (auto& phase : trial) phase = std::conj(phase);
    auto second = pathTie.paths[0]; ++second.delayMotion; pathTie.paths.push_back(second);
    rejected(backend, pathTie);
    auto threshold = tone;
    threshold.minimumCoherence = oracle(threshold)[0].coherence;
    rejected(backend, threshold);
    // A losing path can still require repair. Compact publication must retain
    // the preceding winner's exact bytes as well as that later repair flag.
    auto losingTie = fixture(1, 1, depth, true, 1, 1);
    std::vector<Reduction::Cell> preceding, repaired;
    require(backend.execute(losingTie, preceding) == Reduction::Status::completed &&
      preceding[0].valid && !preceding[0].reserved, "Preceding winner fixture failed");
    second = losingTie.paths[0]; ++second.delayMotion;
    for (uint32_t age = 0; age < depth; ++age) {
      second.source[age] = losingTie.samples.size();
      losingTie.samples.push_back(age ? std::complex<double>{} : std::complex<double>{1e-3, 0});
    }
    losingTie.paths.push_back(second);
    require(backend.execute(losingTie, repaired) == Reduction::Status::completed, "Losing-path repair fixture failed");
    preceding[0].reserved = 1;
    require(repaired.size() == 1 && !std::memcmp(&preceding[0], &repaired[0], sizeof(Reduction::Cell)),
      "Compact publication lost a prior winner or a losing path's mandatory repair flag");
  }
}
void compactReadback(blah2::VulkanCoherentReduction& backend) {
  for (uint32_t depth : {2u, 4u, 8u}) for (bool refine : {false, true}) {
    auto request = fixture(4, 23, depth, refine);
    request.beamCount = 3; request.beams.assign(request.samples.size(), 2);
    for (size_t i = 0; i < request.beams.size(); i += 17) request.beams[i] = 0;
    request.guidedMotion.resize(uint64_t(request.rows) * request.columns);
    for (uint32_t cell = 0; cell < request.guidedMotion.size(); ++cell)
      request.guidedMotion[cell] = cell % 4 == 0 ? 0x10000u : uint32_t(int(cell % 3) - 1) & 255u;
    std::vector<Reduction::Cell> dense;
    require(backend.execute(request, dense) == Reduction::Status::completed, "Dense guided fixture failed");
    for (bool active : {false, true}) {
      if (active) for (uint32_t cell = 0; cell < request.guidedMotion.size(); cell += 3) request.activeCells.push_back(cell);
      const size_t count = request.outputCellsCount();
      size_t supported = 0;
      for (size_t i = 0; i < count; ++i) {
        const auto cell = request.activeCells.empty() ? uint32_t(i) : request.activeCells[i];
        supported += !(request.guidedMotion[cell] & 0x10000u);
      }
      std::vector<Reduction::Cell> borrowed(count);
      request.outputCells = borrowed.data(); request.outputCount = count;
      const auto before = backend.statistics(); const auto result = backend.executeBatch({&request});
      const auto after = backend.statistics();
      require(result[0].status == Reduction::Status::completed && result[0].cells.empty() &&
        result[0].values().data() == borrowed.data() && after.submissions == before.submissions + 1 &&
        after.fences == before.fences + 1 && after.deviceReadbackBytes - before.deviceReadbackBytes == supported * 32,
        "Guided compaction changed borrowed ownership, fence count, or compact readback bytes");
      for (size_t i = 0; i < count; ++i) {
        const auto cell = request.activeCells.empty() ? uint32_t(i) : request.activeCells[i];
        require(!std::memcmp(&borrowed[i], &dense[cell], sizeof(Reduction::Cell)),
          "Guided/active compaction changed output order, numerical bits, or repair flags");
      }
      request.outputCells = nullptr; request.outputCount = 0;
      parity(backend, request);
    }
    // Reusing retained storage for an empty dispatch must not expose prior
    // winners. The borrowed output still has the caller's full active shape.
    std::fill(request.guidedMotion.begin(), request.guidedMotion.end(), 0x10000u);
    const Reduction::Cell poison{{3, 4}, .5, 1, 1, 2, 3, 1, 1};
    std::vector<Reduction::Cell> destination(request.outputCellsCount(), poison);
    request.outputCells = destination.data(); request.outputCount = destination.size();
    const auto before = backend.statistics(); const auto result = backend.executeBatch({&request});
    require(result[0].status == Reduction::Status::completed &&
      backend.statistics().deviceReadbackBytes == before.deviceReadbackBytes,
      "Unsupported guide cells consumed device result readback");
    const Reduction::Cell empty{};
    for (const auto& cell : destination)
      require(!std::memcmp(&cell, &empty, sizeof(cell)), "Empty guided dispatch retained a prior winner");
  }
}
void indexedGuideParity(blah2::VulkanCoherentReduction& indexed, blah2::VulkanCoherentReduction& linear) {
  for (uint32_t depth : {2u, 4u, 8u}) for (bool refine : {false, true}) {
    auto request = fixture(3, 37, depth, refine, 1, 5);
    const auto original = request.paths; request.paths.clear();
    for (uint32_t row = 0; row < request.rows; ++row) for (int doppler = -2; doppler <= 2; ++doppler)
      for (const auto& base : original) if (base.row == row) {
        auto first = base, second = base;
        first.dopplerMotion = second.dopplerMotion = doppler;
        first.end = 17; second.first = 20; // Two ordered spans with an unsupported gap.
        request.paths.push_back(first); request.paths.push_back(second);
      }
    request.guidedMotion.resize(uint64_t(request.rows) * request.columns);
    for (uint32_t cell = 0; cell < request.guidedMotion.size(); ++cell)
      request.guidedMotion[cell] = cell % 11 ? (uint32_t(int(cell % 7) - 3) & 255u) |
        ((uint32_t(int((cell / 7) % 7) - 3) & 255u) << 8u) : 0x10000u;
    for (uint32_t mode = 0; mode < 3; ++mode) {
      if (mode == 1) for (uint32_t cell = 0; cell < request.guidedMotion.size(); cell += 3)
        request.activeCells.push_back(cell);
      // The historical guide compares low bytes. Wider sorted motions must
      // retain that behavior through the exact linear fallback.
      if (mode == 2) for (auto& path : request.paths) path.delayMotion += 256;
      request.validate(); std::vector<Reduction::Cell> actual, expected;
      require(indexed.execute(request, actual) == Reduction::Status::completed &&
        linear.execute(request, expected) == Reduction::Status::completed && actual.size() == expected.size() &&
        !std::memcmp(actual.data(), expected.data(), actual.size() * sizeof(Reduction::Cell)),
        "Guided path lookup changed support, exact numerical bits, winner, or repair flags");
    }
    // Signed-byte endpoints use the same lookup as ordinary motions. Paths
    // need not occupy every row, and an empty row must retain empty output.
    auto endpoints = fixture(3, 7, depth, refine, 1, 1);
    endpoints.paths.erase(endpoints.paths.begin() + 1);
    for (auto& path : endpoints.paths) {
      path.delayMotion = path.row ? 127 : -128;
      path.dopplerMotion = path.row ? -128 : 127;
    }
    endpoints.guidedMotion.resize(21);
    for (uint32_t cell = 0; cell < endpoints.guidedMotion.size(); ++cell)
      endpoints.guidedMotion[cell] = cell < 7 ? 128u | (127u << 8u) : 127u | (128u << 8u);
    endpoints.validate(); std::vector<Reduction::Cell> actual, expected;
    require(indexed.execute(endpoints, actual) == Reduction::Status::completed &&
      linear.execute(endpoints, expected) == Reduction::Status::completed && actual.size() == expected.size() &&
      !std::memcmp(actual.data(), expected.data(), actual.size() * sizeof(Reduction::Cell)),
      "Guided path lookup changed signed-byte endpoint or empty-row behavior");
  }
  std::cout << "guided_path_index exact_bits=1 depths=2,4,8 gaps=1 compact=1 signed_motion=1 wide_motion_fallback=1\n";
}
void indexedGuideBenchmark(blah2::VulkanCoherentReduction& indexed, blah2::VulkanCoherentReduction& linear) {
  for (uint32_t depth : {2u, 4u, 8u}) {
    auto request = fixture(601, 511, depth, true, 1, 1);
    const auto original = request.paths; request.paths.clear();
    for (const auto& base : original) for (int doppler = -4; doppler <= 4; ++doppler)
      for (int delay = -2; delay <= 2; ++delay) {
        auto path = base; path.delayMotion = delay; path.dopplerMotion = doppler;
        request.paths.push_back(path);
      }
    request.guidedMotion.resize(uint64_t(request.rows) * request.columns);
    for (uint32_t cell = 0; cell < request.guidedMotion.size(); ++cell) {
      request.guidedMotion[cell] = (uint32_t(int(cell % 5) - 2) & 255u) |
        ((uint32_t(int((cell / 5) % 9) - 4) & 255u) << 8u);
      if (cell % 11) request.activeCells.push_back(cell);
    }
    request.validate();
    std::vector<Reduction::Cell> actual, expected;
    for (uint32_t iteration = 0; iteration < 3; ++iteration) {
      std::array<double, 2> wall{}, packing{}, gpu{}, readback{};
      for (uint32_t order = 0; order < 2; ++order) {
        const uint32_t route = order ^ (iteration & 1u);
        auto& backend = route ? indexed : linear; auto& output = route ? actual : expected;
        const auto before = backend.statistics(); const auto start = std::chrono::steady_clock::now();
        require(backend.execute(request, output) == Reduction::Status::completed, "Guided benchmark failed");
        const auto after = backend.statistics();
        wall[route] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        packing[route] = after.packingMilliseconds - before.packingMilliseconds;
        gpu[route] = after.gpuMilliseconds - before.gpuMilliseconds;
        readback[route] = after.readbackMilliseconds - before.readbackMilliseconds;
      }
      require(actual.size() == expected.size() &&
        !std::memcmp(actual.data(), expected.data(), actual.size() * sizeof(Reduction::Cell)),
        "Guided performance route changed exact output or repair flags");
      if (iteration) std::cout << "guided_path_benchmark depth=" << depth << " cells=" << request.outputCellsCount()
        << " motions=45 iteration=" << iteration << " linear_wall_ms=" << wall[0] << " indexed_wall_ms=" << wall[1]
        << " linear_gpu_ms=" << gpu[0] << " indexed_gpu_ms=" << gpu[1]
        << " linear_pack_ms=" << packing[0] << " indexed_pack_ms=" << packing[1]
        << " linear_readback_ms=" << readback[0] << " indexed_readback_ms=" << readback[1] << " exact_bits=1\n";
    }
  }
}
void divisionPruningParity(blah2::VulkanCoherentReduction& pruned, blah2::VulkanCoherentReduction& reference) {
  uint32_t cases = 0;
  const auto compare = [&](const Reduction::Request& request) {
    std::vector<Reduction::Cell> actual, expected;
    require(pruned.execute(request, actual) == Reduction::Status::completed &&
      reference.execute(request, expected) == Reduction::Status::completed,
      "Pruned/unpruned FP64 qualification did not complete");
    require(actual.size() == expected.size() &&
      !std::memcmp(actual.data(), expected.data(), actual.size() * sizeof(Reduction::Cell)),
      "Division pruning changed numerical bits, path/trial identity, or mandatory repair flags");
    ++cases;
  };
  for (uint32_t depth : {2u, 4u, 8u}) for (bool refine : {false, true}) for (int direction : {-1, 1}) {
    const double tolerance = 512 * std::numeric_limits<double>::epsilon() * depth;
    const auto orient = [&](Reduction::Request& request) {
      if (direction < 0) for (auto& trial : request.residualPhase)
        for (auto& phase : trial) phase = std::conj(phase);
    };
    for (double scale : {1e-280, 1., 1e280}) {
      auto request = fixture(3, 19, depth, refine, scale); orient(request);
      for (double minimum : {0., tolerance, 2 * tolerance, 3 * tolerance, .01, .6, 1.}) {
        request.minimumCoherence = minimum; compare(request);
      }
    }
    auto boundary = fixture(1, 1, depth, refine, 1, 1); orient(boundary);
    boundary.minimumCoherence = 0;
    const double coherence = oracle(boundary)[0].coherence;
    // Both sides of the original one-tolerance repair envelope and of the
    // conservative two-tolerance pruning boundary, including adjacent doubles.
    for (double distance : {-4., -2.001, -2., -1.999, -1., -.5, 0., .5, 1., 1.999, 2., 2.001, 4.}) {
      const double minimum = std::clamp(coherence + distance * tolerance, 0., 1.);
      boundary.minimumCoherence = minimum; compare(boundary);
      boundary.minimumCoherence = std::max(0., std::nextafter(minimum, 0.)); compare(boundary);
      boundary.minimumCoherence = std::min(1., std::nextafter(minimum, 1.)); compare(boundary);
    }
    boundary.minimumCoherence = .6; boundary.samples.assign(depth, {1, 0});
    for (double distance : {-4., -1., 0., 1., 4.}) {
      const double gain = std::sqrt(1 + 1e-9 + distance * tolerance);
      boundary.paths[0].phase.fill({gain, 0}); compare(boundary);
    }
    auto exceptional = fixture(1, 1, depth, refine, 1, 1); orient(exceptional);
    exceptional.paths[0].phase[0] = {std::numeric_limits<double>::max(), 0}; compare(exceptional);
    exceptional = fixture(1, 1, depth, refine, 1, 1); orient(exceptional);
    exceptional.samples[0] = {std::numeric_limits<double>::denorm_min(), 0}; compare(exceptional);
    if (refine) {
      auto fallback = fixture(3, 19, depth, true); orient(fallback);
      fallback.residualPhase[2 * depth - 1][depth - 1] *= std::polar(.7, .17);
      fallback.minimumCoherence = .6; compare(fallback);
      // A weak later path's phase tie must still mark repair even when an
      // earlier path has already supplied a stronger accepted winner.
      auto losingTie = fixture(1, 1, depth, true, 1, 1); orient(losingTie);
      auto second = losingTie.paths[0]; ++second.delayMotion;
      for (uint32_t age = 0; age < depth; ++age) {
        second.source[age] = losingTie.samples.size();
        losingTie.samples.push_back(age ? std::complex<double>{} : std::complex<double>{1e-3, 0});
      }
      losingTie.paths.push_back(second); compare(losingTie);
    }
  }
  std::cout << "coherent_division_pruning_bitwise_cases=" << cases << std::endl;
}
void parallelPathParity(blah2::VulkanCoherentReduction& parallel, blah2::VulkanCoherentReduction& serial,
    bool preservesFloat64Subnormals) {
  uint32_t cases = 0;
  const auto compare = [&](const Reduction::Request& request, bool parallelExpected = true) {
    std::vector<Reduction::Cell> actual, expected;
    const auto before = parallel.parallelPathBanks();
    require(parallel.execute(request, actual) == Reduction::Status::completed &&
      serial.execute(request, expected) == Reduction::Status::completed,
      "Parallel/serial FP64 qualification did not complete");
    require(parallel.parallelPathBanks() == before + uint64_t(parallelExpected),
      "Path-parallel dispatch or narrow serial fallback was not exercised");
    require(actual.size() == expected.size() &&
      !std::memcmp(actual.data(), expected.data(), actual.size() * sizeof(Reduction::Cell)),
      "Ordered path fold changed numerical bits, winner identity, or mandatory repair flags");
    ++cases; return actual;
  };
  // Partial rounds, workgroups crossing rows, both directions and extreme
  // normal scales; sparse active indices and first-mismatched beam histories.
  for (uint32_t paths : {8u, 9u, 15u, 16u, 17u, 33u}) for (int direction : {-1, 1})
    for (double scale : {1e-280, 1., 1e280}) {
      auto request = fixture(5, 19, 8, true, scale, paths); request.minimumCoherence = .6;
      if (direction < 0) for (auto& trial : request.residualPhase)
        for (auto& phase : trial) phase = std::conj(phase);
      compare(request); parity(parallel, request);
      for (uint32_t cell = 0; cell < request.rows * request.columns; ++cell)
        if (cell % 3) request.activeCells.push_back(cell);
      compare(request);
      request.beamCount = 3; request.beams.assign(request.samples.size(), 2);
      for (size_t i = 0; i < request.paths.size(); ++i) {
        const auto& path = request.paths[i]; const uint32_t age = uint32_t(i % 8);
        request.beams[path.source[age] + 5 + path.shift[age]] = i % 2 ? 0 : 3;
      }
      compare(request);
    }
  auto ragged = fixture(6, 19, 8, true, 1, 33);
  const std::array<uint32_t, 6> counts{8, 0, 15, 1, 17, 33};
  std::vector<Reduction::Path> kept;
  for (uint32_t row = 0; row < ragged.rows; ++row)
    for (uint32_t path = 0; path < counts[row]; ++path) kept.push_back(ragged.paths[row * 33 + path]);
  ragged.paths = std::move(kept); compare(ragged);
  auto fallback = ragged; fallback.residualPhase[15][7] *= std::polar(.7, .17);
  compare(fallback, false); parity(parallel, fallback, false);
  fallback = ragged; fallback.guidedMotion.assign(ragged.rows * ragged.columns, 0x10000u);
  compare(fallback, false);
  fallback = fixture(2, 19, 8, true, 1, 1); compare(fallback, false);

  // A separated winner at path zero, followed by weaker constant histories.
  // Set minimum=.6 so only each constant history's DC trial is accepted.
  const auto ordered = [] {
    auto request = fixture(1, 1, 8, true, 1, 1); request.minimumCoherence = .6;
    const auto prototype = request.paths.front(); request.paths.clear(); request.samples.clear();
    for (uint32_t index = 0; index < 17; ++index) {
      auto path = prototype; path.delayMotion = int32_t(index); path.whiteNoiseGain = 1 + .1 * index;
      path.phase.fill({1, 0});
      for (uint32_t age = 0; age < request.depth; ++age) {
        path.source[age] = request.samples.size(); request.samples.emplace_back(1. / (index + 1), 0);
      }
      request.paths.push_back(path);
    }
    return request;
  };
  const auto separated = compare(ordered());
  require(separated[0].valid && !separated[0].reserved && separated[0].delayMotion == 0,
    "Ordered fold baseline is not a separated path-zero winner");
  for (uint32_t index : {1u, 7u, 8u, 15u, 16u}) {
    for (double gain : {1., 1. + 8 * std::numeric_limits<double>::epsilon()}) {
      auto tie = ordered();
      for (auto source : tie.paths[index].source) tie.samples[source] = {gain, 0};
      const auto result = compare(tie);
      require(result[0].valid && result[0].reserved && result[0].delayMotion == 0,
        "Cross-round tie did not preserve the first winner and mandatory repair");
    }
    auto late = ordered(); late.minimumCoherence = .01;
    for (uint32_t age = 0; age < late.depth; ++age)
      late.samples[late.paths[index].source[age]] = age ? std::complex<double>{} : std::complex<double>{1e-3, 0};
    require(compare(late)[0].reserved, "Losing path phase ambiguity was omitted from the ordered fold");
    late = ordered(); late.samples[late.paths[index].source[0]] = {std::numeric_limits<double>::denorm_min(), 0};
    require(compare(late)[0].reserved, "Losing path nonordinary source failed to request repair");
    late = ordered();
    for (auto source : late.paths[index].source) late.samples[source] = {std::numeric_limits<double>::max(), 0};
    require(compare(late)[0].reserved, "Path amplitude overflow failed to request repair");
    // The hypothetical losing result has a subnormal imaginary component,
    // while source, normalized values and comparator amplitude are ordinary.
    // Eager result formation/checking in exactPath would spuriously repair.
    late = ordered(); late.paths[index].phase.fill({1, 1e-40});
    for (auto source : late.paths[index].source) late.samples[source] = {1e-280, 0};
    const auto ignored = compare(late);
    require(ignored[0].valid && !ignored[0].reserved && ignored[0].delayMotion == 0,
      "A losing result's nonordinary component spuriously requested repair");
    // Later speculative winners/repairs must never overwrite the winner
    // retained immediately before the first canonical repair.
    late = ordered(); late.samples[late.paths[index].source[0]] = {std::numeric_limits<double>::denorm_min(), 0};
    for (uint32_t after = index + 1; after < late.paths.size(); ++after)
      for (auto source : late.paths[after].source) late.samples[source] = {10. + after, 0};
    const auto stopped = compare(late);
    require(stopped[0].reserved && stopped[0].valid && stopped[0].delayMotion == 0,
      "Speculative paths changed the winner after the first ordered repair");
  }
  auto early = ordered(); early.paths[0].phase.fill({1, 1e-40});
  for (auto source : early.paths[0].source) early.samples[source] = {1e-280, 0};
  auto isolated = early; isolated.paths.resize(1);
  const auto isolatedOracle = oracle(isolated);
  require(isolatedOracle[0].valid && std::fpclassify(isolatedOracle[0].amplitude.imag()) == FP_SUBNORMAL,
    "Winning-only repair fixture no longer produces a host IEEE subnormal component");
  const auto repaired = compare(early);
  if (preservesFloat64Subnormals)
    require(repaired[0].reserved && !repaired[0].valid,
      "A winning result's nonordinary component lost its mandatory repair");
  auto boundary = fixture(1, 1, 8, true, 1e-3, 1); boundary.minimumCoherence = 0;
  boundary.paths[0].phase.fill({1, 0});
  const double boundaryCoherence = oracle(boundary)[0].coherence;
  for (uint32_t index : {7u, 8u, 16u}) for (double distance : {-4., -1., 0., 1., 4.}) {
    auto request = ordered();
    for (uint32_t age = 0; age < request.depth; ++age)
      request.samples[request.paths[index].source[age]] = boundary.samples[age];
    request.minimumCoherence = std::clamp(boundaryCoherence +
      distance * 512 * std::numeric_limits<double>::epsilon() * request.depth, 0., 1.);
    compare(request);
  }
  auto borrowed = ragged; std::vector<Reduction::Cell> destination(borrowed.outputCellsCount());
  borrowed.outputCells = destination.data(); borrowed.outputCount = destination.size(); compare(borrowed);
  // Mixed serial/parallel banks share one submission and immutable packing.
  std::array<Reduction::Request, 3> requests{fixture(3, 19, 2, true), ragged, fixture(3, 19, 8, true, 1, 15)};
  requests[2].activeCells = {1, 8, 19, 38, 55};
  const Reduction::Batch batch{&requests[0], &requests[1], &requests[2]};
  const auto before = parallel.statistics(); const auto beforeParallel = parallel.parallelPathBanks();
  const auto actual = parallel.executeBatch(batch); const auto expected = serial.executeBatch(batch);
  require(parallel.statistics().submissions == before.submissions + 1 &&
    parallel.statistics().fences == before.fences + 1 && parallel.parallelPathBanks() == beforeParallel + 2,
    "Mixed parallel/serial batch changed dispatch or submission ownership");
  for (size_t i = 0; i < requests.size(); ++i) {
    require(actual[i].status == Reduction::Status::completed && expected[i].status == Reduction::Status::completed &&
      actual[i].values().size() == expected[i].values().size() &&
      !std::memcmp(actual[i].values().data(), expected[i].values().data(), actual[i].values().size() * sizeof(Reduction::Cell)),
      "Mixed parallel/serial batch changed exact cell bits");
  }
  require(serial.parallelPathBanks() == 0, "Serial numerical reference unexpectedly dispatched parallel paths");
  std::cout << "coherent_path_parallel_bitwise_cases=" << cases << " mixed_batch_banks=3" << std::endl;
}
Reduction::Request fifteenPaths(uint32_t depth, bool refine) {
  // Each age/row is packed once. Fifteen (3 Doppler x 5 delay) paths share
  // immutable source rows, as in the real reducer, instead of allocating a
  // complete input history per path and exceeding the request memory bound.
  auto r = fixture(601, 1261, depth, refine, 1, 1);
  const auto rows = std::move(r.paths); r.paths.clear();
  for (const auto& row : rows) for (int doppler = -1; doppler <= 1; ++doppler)
    for (int delay = -2; delay <= 2; ++delay) {
      const int oldestRow = int(row.row) + doppler * int(depth - 1);
      if (oldestRow < 0 || oldestRow >= int(r.rows)) continue;
      auto path = row; path.delayMotion = delay; path.dopplerMotion = doppler;
      path.first = uint32_t(std::max(0, -delay * int(depth - 1)));
      path.end = r.columns - uint32_t(std::max(0, delay * int(depth - 1)));
      for (uint32_t age = 0; age < depth; ++age) {
        path.source[age] = (uint64_t(int(row.row) + doppler * int(age)) * depth + age) * r.columns;
        path.shift[age] = delay * int(age);
      }
      r.paths.push_back(path);
    }
  r.minimumCoherence = .6; r.validate(); return r;
}
void projectionSourceCacheParity(blah2::VulkanCoherentReduction& backend, bool checkTransport = false) {
  using Request = Reduction::ProjectionRequest;
  using Complex = std::complex<double>;
  constexpr uint32_t ages = 4, columns = 8, channels = 2;
  constexpr uint64_t sliceBytes = columns * channels * sizeof(Complex);
  const auto make = [](uint64_t sequence, uint64_t generation = 17) {
    Request r; r.channels = channels; r.epoch = 7; r.sequence = sequence;
    r.sourceSliceCount = ages; r.sourcePayloadMask = 15;
    r.weights = {{.5, .25}, {-.25, .5}};
    for (uint32_t age = 0; age < ages; ++age) {
      const uint64_t seq = sequence - age;
      auto& s = r.sourceSlices[age];
      s.seal = seq + 1; s.generation = generation; s.epoch = r.epoch; s.sequence = seq;
      s.firstSample = seq * 100; s.endSample = s.firstSample + 100;
      s.sourceOffset = r.sourceSamples.size(); s.samples = channels * columns;
      s.firstRow = 0; s.rows = 1; s.columns = columns; s.channels = channels;
      r.firstSamples[age] = s.firstSample; r.endSamples[age] = s.endSample;
      for (uint32_t ch = 0; ch < channels; ++ch)
        for (uint32_t col = 0; col < columns; ++col)
          r.sourceSamples.emplace_back(double(seq * 32 + ch * 8 + col) / 16.,
            double(seq * 7 + ch * 3 + col) / 32.);
      Reduction::ProjectionProfile p; p.source = s.sourceOffset; p.channelStride = columns;
      r.profiles.push_back(p);
      for (uint32_t col = 0; col < columns; ++col)
        r.points.push_back({age, col, 0, 0, {.5, -.25}});
    }
    r.validate(); return r;
  };
  uint64_t successful = 0;
  const auto check = [&](const Request& input, uint32_t mask, uint64_t expectedReused, bool refillMirrors = false) {
    auto wire = input; wire.sourcePayloadMask = mask;
    // Poison every omitted span: any accidental read of IPC holes must fail.
    for (uint32_t i = 0; i < ages; ++i) if (!(mask & (1u << i))) {
      const auto& s = wire.sourceSlices[i];
      for (uint64_t j = 0; j < s.samples; ++j)
        wire.sourceSamples[s.sourceOffset + j] = {std::numeric_limits<double>::quiet_NaN(), 99.};
    }
    const auto out = backend.projectSpatial(wire);
    require(out.status == Reduction::Status::completed && out.cells.size() == input.points.size(),
      "Source cache did not complete physical fixture");
    require(out.sourceAccountingAvailable == 1 && out.retainedSourceMask == 7 &&
      out.sourceUploadBytes + out.sourceReuseBytes == ages * sliceBytes &&
      out.sourceReuseBytes == expectedReused && out.sourceResidentBytes == 3 * sliceBytes,
      "Source cache upload/reuse/resident partition differs");
    if (checkTransport) {
      const auto t = backend.projectionTransportEvidence();
      require(t.stagedMask == 7 && t.allocatedBytes <= Reduction::maximumBytes,
        "Three distinct local projection roles must fit the aligned joint fixture budget");
      for (size_t role = 0; role < t.hostHeaps.size(); ++role)
        require(t.hostHeaps[role] != t.shaderHeaps[role] &&
          (t.shaderFlags[role] & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), "Projection descriptor did not change heaps");
      const auto appendedWeights = input.weights.size() * sizeof(Complex);
      require(t.sourceCopies == out.sourceUploadBytes + appendedWeights + (refillMirrors ? expectedReused : 0) &&
        t.metadataCopies == (input.profiles.size() * blah2::integration::coherent_gpu::projectionProfileWords +
          input.points.size() * blah2::integration::coherent_gpu::projectionPointWords) * 4 &&
        t.outputCopies == input.points.size() * sizeof(Reduction::ProjectionCell),
        "Projection copied an omitted source, missed a restored mirror, or transferred a stale high-water tail");
    }
    for (size_t i = 0; i < input.points.size(); ++i) {
      const auto& p = input.points[i];
      Complex expected{};
      for (uint32_t ch = 0; ch < channels; ++ch)
        expected += input.weights[ch] * input.sourceSamples[p.profile * channels * columns + ch * columns + p.column];
      expected *= p.phase;
      require(!out.cells[i].repair && !out.cells[i].reserved &&
        std::memcmp(&expected, &out.cells[i].value, sizeof(Complex)) == 0,
        "Cached physical projection differs from independent ordered oracle");
    }
    ++successful;
  };
  check(make(20), 15, 0);                        // cold admission
  check(make(20), 8, 3 * sliceBytes);            // same frame, poisoned omitted bytes
  auto wider = make(20);
  const auto originalPoints = wider.points;
  wider.points.insert(wider.points.end(), originalPoints.begin(), originalPoints.end());
  check(wider, 8, 3 * sliceBytes, true);              // metadata/output growth keeps source allocation
  const auto ordinaryReduction = fixture(2, 7, 2, false);
  std::vector<Reduction::Cell> reduced;
  require(backend.execute(ordinaryReduction, reduced) == Reduction::Status::completed,
    "Reduction growth fixture failed before source retention check");
  check(make(20), 8, 3 * sliceBytes, true);     // admitted reduction growth keeps cached sources
  check(make(21), 9, 2 * sliceBytes);            // rotate ages, no source-offset identity dependence
  auto fresh = make(30, 19); fresh.sourcePayloadMask = 8;
  const auto miss = backend.projectSpatial(fresh);
  require(miss.status == Reduction::Status::unsupported && miss.sourceCacheMiss == 1 &&
    !miss.retainedSourceMask, "Missing generation seal did not request complete-byte retry");
  check(make(30, 19), 15, 0);
  auto rebound = make(30, 19); rebound.sourceSamples[0] += Complex{1., 0.};
  const auto rejected = backend.projectSpatial(rebound);
  require(rejected.status != Reduction::Status::completed && !rejected.retainedSourceMask,
    "Immutable source seal accepted changed full-payload bytes");
  check(make(40, 23), 15, 0);
  auto dense = make(41, 23); dense.sourceSliceCount = 0; dense.sourcePayloadMask = 0;
  const auto ordinary = backend.projectSpatial(dense);
  require(ordinary.status == Reduction::Status::completed && !ordinary.retainedSourceMask,
    "Nonresident tile did not retain dense fallback");
  check(make(40, 23), 8, 3 * sliceBytes);        // unrelated dense tile must not overwrite suffix
  auto largerDense = make(41, 23);
  largerDense.sourceSliceCount = 0; largerDense.sourcePayloadMask = 0;
  largerDense.sourceSamples.resize(largerDense.sourceSamples.size() * 4, {13., -.5});
  const auto moved = backend.projectSpatial(largerDense);
  require(moved.status == Reduction::Status::completed && moved.sourceAccountingAvailable == 1 &&
    moved.sourceResidentBytes == 0 && !moved.retainedSourceMask,
    "Dense prefix growth did not explicitly report optional source eviction");
  check(make(40, 23), 15, 0);                   // retain larger prefix, one full sealed admission
  check(make(40, 23), 8, 3 * sliceBytes);
  auto agedRebound = make(41, 23);
  agedRebound.sourceSamples[3 * channels * columns] += Complex{1., 0.};
  const auto agedRejected = backend.projectSpatial(agedRebound);
  require(agedRejected.status != Reduction::Status::completed && !agedRejected.retainedSourceMask,
    "Aged-out known source seal accepted changed full-payload bytes");
  std::cout << "projection_source_cache_parity successful=" << successful
    << " cold_rotate_gap_rebind_poison_dense=passed" << std::endl;
}

void projectionInputParity(Reduction::Backend& backend) {
  using Range = blah2::integration::RangeMigrationReplay;
  using Complex = std::complex<double>;
  using Request = Reduction::ProjectionRequest;
  const auto sameBits = [](const Complex& a, const Complex& b) {
    return std::memcmp(&a, &b, sizeof(a)) == 0;
  };
  require(backend.spatialProjectionAvailable(), "Physical device does not provide the projection capability");

  const auto before = backend.statistics();
  constexpr uint32_t columns = 40, channels = 2;
  const auto kernel = Range::prepareProfile(.375, 19., 128);
  Request request;
  request.channels = channels; request.epoch = 7; request.sequence = 12;
  request.firstSamples[0] = 1100; request.endSamples[0] = 1200;
  request.firstSamples[1] = 1000; request.endSamples[1] = 1100;
  request.sourceSamples.resize(5 * columns);
  for (size_t i = 0; i < request.sourceSamples.size(); ++i)
    request.sourceSamples[i] = {double(i % 31) / 37. + .125, double(i % 23) / 29. - .625};
  // The fifth row lies outside every requested support.
  request.sourceSamples[4 * columns + 3] = {std::numeric_limits<double>::quiet_NaN(), 0};
  request.weights = {{.75, -.1875}, {.3125, .28125}, {-.4375, .34375}, {.875, -.5625}};
  Reduction::ProjectionProfile direct, fractional;
  direct.channelStride = columns;
  fractional.source = channels * columns;
  fractional.channelStride = columns; fractional.taps = uint32_t(kernel.weights().size());
  fractional.first = int32_t(kernel.firstOffset()); fractional.coefficients = kernel.weights();
  request.profiles = {direct, fractional};
  const uint32_t first = uint32_t(-kernel.firstOffset());
  const uint32_t last = uint32_t(int64_t(columns - 1) - kernel.lastOffset());
  request.points = {{0, 0, 2, 0, {.375, -.625}}, {1, first, 0, 0, {-.625, .375}},
    {1, last, 2, 0, {.6875, -.3125}}, {0, columns - 1, 0, 0, {-.875, -.1875}},
    {1, first, 2, 0, {.8125, .4375}}};
  request.validate();

  // Use the existing scalar interpolation owner, independently of the new
  // projection helper. Distinct channel rows, weight slices and phases detect
  // accidental reuse across requests or output positions.
  const auto reference = [&](const Request& input, const Reduction::ProjectionPoint& point) {
    Complex value{};
    const uint32_t row = point.profile == 0 ? 0 : channels;
    for (uint32_t ch = 0; ch < channels; ++ch) {
      const Complex z = point.profile == 0 ? input.sourceSamples[(row + ch) * columns + point.column] :
        Range::sampleProfile(input.sourceSamples, columns, row + ch, point.column, kernel);
      value += input.weights[point.weightBase + ch] * z;
    }
    return value * point.phase;
  };
  const auto checkOrdinary = [&](const Request& input) {
    const auto actual = backend.projectSpatial(input);
    require(actual.status == Reduction::Status::completed && actual.cells.size() == input.points.size(),
      "Projection capability did not complete the synthetic fixture");
    for (size_t i = 0; i < input.points.size(); ++i) {
      const auto expected = reference(input, input.points[i]);
      require(sameBits(Reduction::projectPointScalar(input, input.points[i]), expected),
        "Scalar projection differs from canonical interpolation or channel/phase order");
      require(actual.cells[i].reserved == 0 && actual.cells[i].repair == 0 &&
        sameBits(actual.cells[i].value, expected), "Ordinary device projection differs bitwise or requested repair");
    }
  };
  checkOrdinary(request);

  const auto rejectWindow = [&](const Request& bad) {
    bool refused = false;
    try { bad.validate(); } catch (const std::invalid_argument&) { refused = true; }
    require(refused, "Projection validator accepted an out-of-range source window");
    const auto rejected = backend.projectSpatial(bad);
    require(rejected.status != Reduction::Status::completed && rejected.cells.empty(),
      "Device published a rejected source window");
  };
  auto invalid = request;
  invalid.points[1].column = first - 1;
  rejectWindow(invalid);
  invalid = request;
  invalid.points[2].column = last + 1;
  rejectWindow(invalid);

  auto exceptional = request;
  exceptional.sourceSamples[channels * columns] = {std::numeric_limits<double>::quiet_NaN(), 0};
  const auto flagged = backend.projectSpatial(exceptional);
  require(flagged.status == Reduction::Status::completed && flagged.cells.size() == request.points.size() &&
    flagged.cells[1].repair == 1 && flagged.cells[4].repair == 1, "Selected nonfinite source lost its repair flag");
  for (size_t i : {size_t(0), size_t(2), size_t(3)})
    require(flagged.cells[i].repair == 0 && flagged.cells[i].reserved == 0 &&
      sameBits(flagged.cells[i].value, reference(exceptional, exceptional.points[i])),
      "Exceptional support contaminated an independent projection");
  bool scalarRefused = false;
  try { (void)Reduction::projectPointScalar(exceptional, exceptional.points[1]); }
  catch (const std::invalid_argument&) { scalarRefused = true; }
  require(scalarRefused, "Scalar repair accepted selected nonfinite interpolation data");

  // A device may request scalar repair for exceptional IEEE-754 arithmetic.
  // An unflagged result still has to preserve both components bit for bit.
  auto sensitive = request;
  sensitive.weights = {{1., 0.}, {0., 0.}};
  sensitive.points.clear();
  const double tiny = std::numeric_limits<double>::denorm_min();
  const std::array<Complex, 4> edgeValues{{{4 * tiny, -2 * tiny}, {-0., 0.},
      {std::numeric_limits<double>::min(), -std::numeric_limits<double>::min()},
      {std::numeric_limits<double>::max() / 4., -std::numeric_limits<double>::max() / 8.}}};
  for (uint32_t i = 0; i < edgeValues.size(); ++i) {
    sensitive.sourceSamples[i] = edgeValues[i];
    sensitive.points.push_back({0, i, 0, 0, {-.5, 0.}});
  }
  sensitive.validate();
  const auto ieee = backend.projectSpatial(sensitive);
  require(ieee.status == Reduction::Status::completed && ieee.cells.size() == sensitive.points.size(),
    "Device did not complete the IEEE-754 fixture");
  const auto subnormal = reference(sensitive, sensitive.points[0]);
  require(std::fpclassify(subnormal.real()) == FP_SUBNORMAL,
    "Host numerical environment cannot qualify the subnormal fixture");
  size_t repaired = 0;
  for (size_t i = 0; i < sensitive.points.size(); ++i) {
    const auto expected = reference(sensitive, sensitive.points[i]);
    const auto& cell = ieee.cells[i];
    require(sameBits(Reduction::projectPointScalar(sensitive, sensitive.points[i]), expected),
      "Scalar exceptional-value repair disagrees with the independent reference");
    require(cell.reserved == 0 && cell.repair <= 1 && (cell.repair || sameBits(cell.value, expected)),
      "Unflagged device result changed an exceptional IEEE-754 value");
    repaired += cell.repair;
  }

  // Same shape and sequence following a reset, with different immutable input
  // bytes. No result from the preceding transaction may survive.
  ++request.epoch;
  request.sourceSamples[0] += Complex(.5, -.25);
  request.weights[0] += Complex(-.125, .25);
  checkOrdinary(request);
  const auto after = backend.statistics();
  require(after.submissions - before.submissions == 4 && after.fences - before.fences == 4 &&
    after.deviceUploadBytes > before.deviceUploadBytes && after.deviceReadbackBytes > before.deviceReadbackBytes,
    "Physical projection did not submit and fence all four valid transactions");
  std::cout << "projection_input_parity direct_and_fractional_points=" << request.points.size()
    << " physical_submissions=4 completed_fences=4 source_edges_rejected=2 selected_nonfinite_repair=1 ieee_points=4 ieee_repairs=" << repaired << std::endl;
}

void inputTransportParity(std::shared_ptr<blah2::Instance> instance, const blah2::Candidate& candidate) {
  using Backend = blah2::VulkanCoherentReduction;
  using Transport = Backend::InputTransport;
  const uint64_t limit = 2 * Reduction::maximumBytes;
  require(Backend::stagingFits(16, (limit - 64) / 2, 32) &&
    !Backend::stagingFits(16, (limit - 64) / 2 + 1, 32) &&
    !Backend::stagingFits(UINT64_MAX, 16, 32) && !Backend::stagingFits(16, UINT64_MAX, 32) &&
    !Backend::stagingFits(16, 16, UINT64_MAX), "Staged input capacity changed its exact bound or overflowed");
  Backend mapped(instance, candidate, false, true, false, Transport::mapped);
  Backend staged(instance, candidate, false, true, false, Transport::staged);
  uint32_t cases = 0;
  const auto compare = [&](const Reduction::Batch& batch) {
    const auto before = staged.statistics();
    const auto actual = staged.executeBatch(batch), expected = mapped.executeBatch(batch);
    require(staged.inputsStaged() && !mapped.inputsStaged() &&
      (staged.sampleProperties() & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
      staged.statistics().submissions == before.submissions + 1 &&
      staged.statistics().fences == before.fences + 1,
      "Staged qualification missed device memory or added a submission/fence");
    for (size_t i = 0; i < batch.size(); ++i) {
      require(actual[i].status == Reduction::Status::completed && expected[i].status == Reduction::Status::completed &&
        actual[i].values().size() == expected[i].values().size() &&
        !std::memcmp(actual[i].values().data(), expected[i].values().data(), actual[i].values().size() * sizeof(Reduction::Cell)),
        "Input staging changed output bits, identity, or mandatory repair flags");
      ++cases;
    }
  };
  for (uint32_t depth : {2u, 4u, 8u}) for (bool refine : {false, true})
    for (double scale : {1e-280, 1., 1e280}) {
      auto request = fixture(5, 19, depth, refine, scale, 15); compare({&request});
      request.beamCount = 3; request.beams.assign(request.samples.size(), 2);
      request.beams[request.paths.front().source[depth - 1] + 5] = 0;
      request.activeCells = {1, 8, 19, 38, 55}; compare({&request});
      request.guidedMotion.assign(request.rows * request.columns, 0x10000u);
      for (const auto& path : request.paths)
        request.guidedMotion[path.row * request.columns + 8] = (uint32_t(path.delayMotion) & 255u) |
          ((uint32_t(path.dopplerMotion) & 255u) << 8u);
      compare({&request});
      // Rewrite retained upload spans: stale device history must not survive.
      for (auto& sample : request.samples) sample *= std::complex<double>{.75, .25};
      compare({&request});
    }
  std::array<Reduction::Request, 3> batch{fixture(3, 19, 2, true), fixture(3, 19, 4, true), fixture(3, 19, 8, true)};
  batch[1].samples[0] = {std::numeric_limits<double>::denorm_min(), 0};
  batch[2].residualPhase[15][7] *= std::polar(.7, .17);
  compare({&batch[0], &batch[1], &batch[2]});
  require(staged.stagedInputBanks() > 0 && mapped.stagedInputBanks() == 0 && staged.stagingFallbacks() == 0,
    "Forced staging qualification silently fell back");
  std::cout << "coherent_input_transport_bitwise_cases=" << cases
    << " staged_input_heap=" << staged.sampleHeap() << " staged_input_flags=" << staged.sampleProperties()
    << " mapped_input_heap=" << mapped.sampleHeap() << " mapped_input_flags=" << mapped.sampleProperties() << std::endl;
}
void fractionalSpatialParity(blah2::VulkanCoherentReduction& backend) {
  using Engine = blah2::integration::CoherentPathEvidence;
  using Complex = std::complex<double>;
  constexpr uint32_t rows = 9, columns = 49, cells = rows * columns;
  Engine::Config config; config.beamCount = 1; config.refineDopplerPhase = true;
  config.minimumCoherence = 0; config.delayMotionBins = config.dopplerMotionBins = 1;
  config.interpolateDelay = true; config.delayDriftPerHz = -.3; config.heterodyneCenterHz = 7;
  config.sourceDomain = {true, 2, 0};
  auto borrowed = std::shared_ptr<Reduction::Backend>(&backend, [](auto*) {});
  Engine cpu(config), accelerated(config, borrowed);
  blah2::integration::TemporalEvidence::Result guide;
  std::vector<uint32_t> beams(cells);
  for (auto& bank : guide.banks) {
    bank.ready = true; bank.motion.resize(cells); bank.validCells.assign(cells, 1);
    for (uint32_t cell = 0; cell < cells; ++cell) {
      beams[cell] = cell % 11 ? 1 : 0;
      bank.motion[cell] = {int8_t(int(cell % 3) - 1), int8_t(int(cell / 3 % 3) - 1)};
      if (!(cell % 17)) bank.validCells[cell] = 0;
    }
  }
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    Engine::SpatialInput spatial; spatial.beams = 1;
    for (uint32_t channel = 0; channel < 2; ++channel) {
      auto map = std::make_shared<Map<Complex>>(rows, columns);
      for (uint32_t c = 0; c < columns; ++c) map->delay.push_back(int(c));
      for (uint32_t r = 0; r < rows; ++r) {
        map->doppler.push_back(double(r) - rows / 2);
        for (uint32_t c = 0; c < columns; ++c)
          map->data[r][c] = {std::sin(.17 * (sequence + r * columns + c + channel)),
            std::cos(.31 * (sequence * (channel + 1) + r + c))};
      }
      spatial.channels.push_back(map.get()); spatial.owners.push_back(std::move(map));
      spatial.weights.push_back(std::polar(.7, .2 * sequence * (channel ? -1 : 1)));
    }
    const auto expected = cpu.process(*spatial.channels[0], 301, sequence, sequence * 10, 100,
      &beams, sequence * 10 + 10, nullptr, nullptr, &spatial, &guide);
    const auto actual = blah2::integration::CoherentReductionTestAccess::spatialGpu(accelerated,
      *spatial.channels[0], 301, sequence, sequence * 10, 100, &beams, sequence * 10 + 10, &spatial, &guide);
    for (size_t index = 0; index < actual.size(); ++index) {
      const auto& a = actual[index]; const auto& b = expected[index];
      require(a.ready == b.ready && a.valid == b.valid && a.firstSamples == b.firstSamples,
        "Fractional Vulkan projection changed support or lineage");
      if (!a.ready) continue;
      require(a.gpuReductionExecuted && a.phaseTrial == b.phaseTrial && a.dopplerOffsetHz == b.dopplerOffsetHz,
        "Fractional Vulkan projection failed or changed the phase winner");
      for (uint32_t cell = 0; cell < cells; ++cell) if (a.valid[cell]) {
        const auto x = a.map->data[cell / columns][cell % columns], y = b.map->data[cell / columns][cell % columns];
        require(std::abs(x - y) <= 2e-12 * std::max(1., std::abs(y)) &&
          std::abs(a.coherence[cell] - b.coherence[cell]) <= 2e-12 &&
          a.whiteRangeNoiseGain[cell] == b.whiteRangeNoiseGain[cell],
          "Fractional Vulkan projection changed complex amplitude, coherence, or interpolation noise gain");
      }
    }
  }
  std::cout << "fractional_spatial_vulkan_parity depths=2,4,8 channels=2 passed\n";
}
void spatialWrapperBenchmark(blah2::VulkanCoherentReduction& backend) {
  using Engine = blah2::integration::CoherentPathEvidence;
  using Complex = std::complex<double>;
  auto borrowed = std::shared_ptr<Reduction::Backend>(&backend, [](auto*) {});
  bool deadlinesMet = true;
  for (uint32_t rows : {257u, 601u}) {
    constexpr uint32_t columns = 511;
    const uint64_t cells = uint64_t(rows) * columns;
    Engine::Config config; config.beamCount = 12; config.refineDopplerPhase = true;
    config.measureTiming = true; config.minimumCoherence = .2; config.sourceDomain = {true, 1, .5};
    Engine accelerated(config, borrowed), selected(config, borrowed);
    const auto admission = accelerated.executionAdmission(rows, columns, 0, 5);
    const bool cpuAdmitted = admission.cpu;
    std::unique_ptr<Engine> cpu = cpuAdmitted ? std::make_unique<Engine>(config) : nullptr;
    blah2::integration::TemporalEvidence::Result guide;
    std::vector<uint32_t> beams(cells);
    for (size_t index = 0; index < guide.banks.size(); ++index) {
      auto& bank = guide.banks[index]; bank.ready = true; bank.motion.resize(cells);
      for (uint64_t cell = 0; cell < cells; ++cell) {
        beams[cell] = cell % 11 ? 1 + uint32_t(cell % config.beamCount) : 0;
        bank.motion[cell] = {int8_t(int((cell + index) % 5) - 2), int8_t(int((cell / 5 + index) % 9) - 4)};
      }
    }
    std::mt19937 random(99123); std::uniform_real_distribution<double> value(-1, 1);
    double maximumGpu = 0, maximumCpu = 0, maximumSelected = 0, preparation = 0, reduction = 0;
    uint64_t paths = 0, bytes = 0, projected = 0, reused = 0, valid = 0;
    for (uint64_t sequence = 1; sequence <= 9; ++sequence) {
      Engine::SpatialInput spatial; spatial.beams = config.beamCount;
      for (uint32_t channel = 0; channel < 5; ++channel) {
        auto map = std::make_shared<Map<Complex>>(rows, columns);
        for (uint32_t column = 0; column < columns; ++column) map->delay.push_back(int(column));
        for (uint32_t row = 0; row < rows; ++row) {
          map->doppler.push_back(double(row) - rows / 2);
          for (auto& sample : map->data[row]) sample = {value(random), value(random)};
        }
        spatial.channels.push_back(map.get()); spatial.owners.push_back(std::move(map));
      }
      for (uint32_t beam = 0; beam < spatial.beams; ++beam)
        for (uint32_t channel = 0; channel < 5; ++channel)
          spatial.weights.push_back(std::polar(.2, .1 * double(beam * channel)));
      const auto process = [&](Engine& engine, bool forceGpu = false) {
        if (forceGpu) return blah2::integration::CoherentReductionTestAccess::spatialGpu(engine,
          *spatial.channels.front(), 91, sequence, sequence * 10, 100,
          &beams, sequence * 10 + 10, &spatial, &guide);
        return engine.process(*spatial.channels.front(), 91, sequence, sequence * 10, 100,
          &beams, sequence * 10 + 10, nullptr, nullptr, &spatial, &guide);
      };
      const auto start = std::chrono::steady_clock::now();
      const auto actual = process(accelerated, true);
      const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
      if (sequence >= 8) maximumGpu = std::max(maximumGpu, elapsed);
      for (const auto& bank : actual) if (bank.ready)
        require(bank.gpuReductionExecuted && !bank.spatialCpuExecuted, "Physical spatial wrapper rejected a bank or used CPU fallback");
      const auto selectedStart = std::chrono::steady_clock::now(); const auto chosen = process(selected);
      const double selectedElapsed = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - selectedStart).count();
      if (sequence >= 8) maximumSelected = std::max(maximumSelected, selectedElapsed);
      for (const auto& bank : chosen) if (bank.ready)
        require(bank.spatialCpuExecuted == cpuAdmitted && bank.gpuReductionExecuted != cpuAdmitted,
          "Spatial policy did not select its qualified bounded route");
      if (cpu) {
        const auto cpuStart = std::chrono::steady_clock::now(); const auto expected = process(*cpu);
        const double cpuElapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - cpuStart).count();
        if (sequence >= 8) maximumCpu = std::max(maximumCpu, cpuElapsed);
        for (size_t index = 0; index < actual.size(); ++index) {
          const auto& a = actual[index]; const auto& b = expected[index];
          require(a.valid == b.valid && a.firstSamples == b.firstSamples && a.dopplerOffsetHz == b.dopplerOffsetHz,
            "Spatial GPU wrapper changed valid support, source samples or residual-phase winner");
          if (!a.ready) continue;
          const auto& policy = chosen[index];
          require(policy.map->data == b.map->data && policy.valid == b.valid && policy.coherence == b.coherence &&
            policy.firstSamples == b.firstSamples && policy.dopplerOffsetHz == b.dopplerOffsetHz,
            "Spatial route selection changed exact CPU output or source lineage");
          for (uint64_t cell = 0; cell < cells; ++cell) if (a.valid[cell]) {
            const auto pa = a.lineageAt(cell), pb = b.lineageAt(cell);
            require(pa.supportSequences() == pb.supportSequences() && pa.delayMotion == pb.delayMotion &&
              pa.dopplerMotion == pb.dopplerMotion, "Spatial GPU wrapper changed measurement lineage");
            const auto x = a.map->data[cell / columns][cell % columns], y = b.map->data[cell / columns][cell % columns];
            require(std::abs(x - y) <= 2e-12 * std::max(1., std::abs(y)) &&
              std::abs(a.coherence[cell] - b.coherence[cell]) <= 2e-12,
              "Spatial GPU wrapper differs from exact CPU beyond the qualified FP64 tolerance");
          }
        }
      }
      if (sequence == 9) for (const auto& bank : actual) {
        preparation += bank.preparationMilliseconds; reduction += bank.reductionMilliseconds;
        paths += bank.reductionRequestPaths; bytes += bank.reductionRequestBytes;
        projected += bank.spatialProjectedSamples; reused += bank.spatialReusedSamples;
        valid += std::count(bank.valid.begin(), bank.valid.end(), uint8_t(1));
      }
    }
    std::cout << "coherent_spatial_wrapper rows=" << rows << " columns=" << columns
      << " channels=5 depths=2,4,8 fragmented_motions=45 gpu_wall_ms=" << maximumGpu
      << " cpu_admitted=" << cpuAdmitted << " cpu_work=" << admission.cpuWork << " cpu_wall_ms=" << maximumCpu
      << " selected_route=" << (cpuAdmitted ? "cpu" : "gpu") << " selected_wall_ms=" << maximumSelected
      << " preparation_ms=" << preparation << " reduction_ms=" << reduction
      << " paths=" << paths << " request_bytes=" << bytes << " valid_cells=" << valid
      << " projected_samples=" << projected << " reused_samples=" << reused << std::endl;
    deadlinesMet &= maximumSelected < 500;
  }
  require(deadlinesMet, "Selected full spatial 2/4/8 wrapper exceeded the 500 ms CPI deadline");
}
void benchmark(blah2::VulkanCoherentReduction& backend) {
  // A bounded physical numerical/performance regression. Three sequential
  // channels share fixture storage, keeping each admitted job below 256 MiB.
  // Full live-replay acceptance remains a separate test of the real motion
  // support, compact occupancy, worker IPC, and upstream/downstream stages.
  bool deadlinesMet = true;
  for (uint32_t depth : {2u, 4u, 8u}) for (bool refine : {false, true})
    for (uint32_t paths : {1u, 15u}) for (uint32_t profile = 0; profile < (paths == 15 ? 3u : 1u); ++profile) {
    auto request = paths == 15 ? fifteenPaths(depth, refine) : fixture(601, 1261, depth, refine, 1, 1);
    request.minimumCoherence = .6;
    if (profile) {
      request.guidedMotion.resize(uint64_t(request.rows) * request.columns);
      for (uint32_t row = 0; row < request.rows; ++row) for (uint32_t column = 0; column < request.columns; ++column) {
        const uint32_t cell = row * request.columns + column;
        const auto delay = uint32_t(int(column % 5) - 2) & 255u;
        const auto doppler = uint32_t(int(row % 3) - 1) & 255u;
        request.guidedMotion[cell] = cell % 4 ? delay | (doppler << 8u) : 0x10000u;
      }
    }
    if (profile == 2) {
      request.beamCount = 12; request.beams.resize(request.samples.size());
      for (uint32_t row = 0; row < request.rows; ++row) for (uint32_t age = 0; age < depth; ++age)
        for (uint32_t column = 0; column < request.columns; ++column) {
          const uint32_t beam = (row + column) % 5 ? 1 + (row / 16 + column / 64) % 12 : 0;
          request.beams[(uint64_t(row) * depth + age) * request.columns + column] = beam;
          if (!age && beam) request.activeCells.push_back(row * request.columns + column);
        }
    }
    // Qualify the full physical workload against FFTW before timing it.
    parity(backend, request);
    const auto before = backend.statistics(); const auto beforeParallel = backend.parallelPathBanks();
    const auto beforeStaged = backend.stagedInputBanks();
    const auto start = std::chrono::steady_clock::now();
    for (int channel = 0; channel < 3; ++channel) {
      std::vector<Reduction::Cell> output;
      require(backend.execute(request, output) == Reduction::Status::completed, "Performance fixture failed");
    }
    const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    const auto after = backend.statistics();
    std::cout << "coherent_benchmark mode=" << (refine ? "radix2-fp64" : "unrefined-fp64")
      << " division_pruning=exact-lower-bound"
      << " parallel_path_banks=" << backend.parallelPathBanks() - beforeParallel
      << " staged_input_banks=" << backend.stagedInputBanks() - beforeStaged
      << " input_heap=" << backend.sampleHeap() << " input_flags=" << backend.sampleProperties()
      << " staging_fallbacks=" << backend.stagingFallbacks()
      << " profile=" << (profile == 0 ? "full" : profile == 1 ? "guided" : "active-beams-guided")
      << " rows=601 columns=1261 channels=3 paths_per_cell=" << paths << " depth=" << depth << " refined=" << refine
      << " wall_ms=" << elapsed << " gpu_ms=" << after.gpuMilliseconds - before.gpuMilliseconds
      << " packing_ms=" << after.packingMilliseconds - before.packingMilliseconds
      << " readback_ms=" << after.readbackMilliseconds - before.readbackMilliseconds
      << " output_cells=" << request.outputCellsCount()
      << " dispatched_cells=" << (after.deviceReadbackBytes - before.deviceReadbackBytes) / (3 * 32)
      << " readback_bytes=" << after.deviceReadbackBytes - before.deviceReadbackBytes << std::endl;
    // Production coherent banks carry the preceding motion guide; array
    // banks additionally carry active beam support. Keep unguided 15-path
    // exhaustive search visible as a diagnostic, but do not misrepresent it
    // as the scheduled live workload.
    if (paths == 1 || profile != 0) deadlinesMet &= elapsed <= 500.;
  }
  // Report every depth/profile before failing so one slow bank does not hide
  // the depth-eight result or the actual guide/beam occupancy measurements.
  require(deadlinesMet, "Exact FP64 physical 3-channel reduction exceeded 500 ms");
}
void batched(blah2::VulkanCoherentReduction& backend) {
  const auto bits = [](const auto& left, const auto& right) { return std::memcmp(&left, &right, sizeof(left)) == 0; };
  for (bool refine : {false, true}) {
    std::array<Reduction::Request, 3> requests{fixture(3, 19, 2, refine), fixture(3, 19, 4, refine), fixture(3, 19, 8, refine)};
    std::array<std::vector<Reduction::Cell>, 3> expected;
    Reduction::Batch pointers;
    for (size_t i = 0; i < requests.size(); ++i) {
      requests[i].beamCount = 12; requests[i].beams.assign(requests[i].samples.size(), uint32_t(i + 1));
      require(backend.execute(requests[i], expected[i]) == Reduction::Status::completed, "Single-bank batch oracle failed");
      pointers.push_back(&requests[i]);
    }
    const auto before = backend.statistics(); const auto actual = backend.executeBatch(pointers); const auto after = backend.statistics();
    require(after.submissions == before.submissions + 1 && after.fences == before.fences + 1 &&
      after.banks == before.banks + 3, "Vulkan 2/4/8 batch used multiple submissions or fences");
    for (size_t bank = 0; bank < actual.size(); ++bank) {
      require(actual[bank].status == Reduction::Status::completed && actual[bank].cells.size() == expected[bank].size(),
        "Batched Vulkan shape/status differs");
      for (size_t i = 0; i < expected[bank].size(); ++i) {
        const auto& a = actual[bank].cells[i]; const auto& b = expected[bank][i];
        require(a.valid == b.valid && bits(a.amplitude, b.amplitude) && bits(a.coherence, b.coherence) &&
          bits(a.phaseOffsetHz, b.phaseOffsetHz) && bits(a.whiteNoiseGain, b.whiteNoiseGain) &&
          a.delayMotion == b.delayMotion && a.dopplerMotion == b.dopplerMotion, "Batched Vulkan output bits or tie winner differ");
      }
    }
    // The process worker binds validated immutable IPC spans and its output
    // span. Keep every owner alive until this synchronous fence/readback ends.
    auto borrowed = requests; std::array<std::vector<Reduction::Cell>, 3> destinations;
    Reduction::Batch views; uint64_t expectedReadback = 0;
    for (size_t bank = 0; bank < borrowed.size(); ++bank) {
      auto& request = borrowed[bank]; const auto& owner = requests[bank];
      request.paths.clear(); request.samples.clear(); request.beams.clear();
      request.borrowedPaths = {owner.paths.data(), owner.paths.size()};
      request.borrowedSamples = {owner.samples.data(), owner.samples.size()};
      request.borrowedBeams = {owner.beams.data(), owner.beams.size()};
      destinations[bank].resize(expected[bank].size());
      request.outputCells = destinations[bank].data(); request.outputCount = destinations[bank].size();
      expectedReadback += request.outputCount * 32; views.push_back(&request);
    }
    const auto beforeBorrow = backend.statistics(); const auto borrowedResults = backend.executeBatch(views);
    const auto afterBorrow = backend.statistics();
    require(afterBorrow.fences == beforeBorrow.fences + 1 && afterBorrow.submissions == beforeBorrow.submissions + 1 &&
      afterBorrow.deviceReadbackBytes - beforeBorrow.deviceReadbackBytes == expectedReadback,
      "Borrowed batch exceeded one fence or compact 32-byte cell readback");
    for (size_t bank = 0; bank < borrowed.size(); ++bank)
      require(borrowedResults[bank].status == Reduction::Status::completed && borrowedResults[bank].cells.empty() &&
        borrowedResults[bank].values().data() == destinations[bank].data() &&
        !std::memcmp(destinations[bank].data(), expected[bank].data(), expected[bank].size() * sizeof(Reduction::Cell)),
        "Owned and borrowed GPU results differ or output was materialized twice");
    auto malformed = borrowed[0]; malformed.borrowedSamples.pointer = nullptr;
    require(backend.executeBatch({&malformed})[0].status == Reduction::Status::unsupported,
      "Null borrowed input accepted");
    malformed = borrowed[0]; malformed.borrowedSamples.pointer = reinterpret_cast<const std::complex<double>*>(uintptr_t(1));
    require(backend.executeBatch({&malformed})[0].status == Reduction::Status::unsupported,
      "Misaligned borrowed input accepted");
    malformed = borrowed[0]; malformed.samples = requests[0].samples;
    require(backend.executeBatch({&malformed})[0].status == Reduction::Status::unsupported &&
      backend.statistics().fences == afterBorrow.fences, "Ambiguous borrowed ownership reached the GPU");
    // One ambiguous bank must not change its accepted neighbours.
    auto tie = fixture(1, 3, 4, false, 1, 1); auto second = tie.paths.front(); second.delayMotion += 1; tie.paths.push_back(second);
    const auto mixed = backend.executeBatch({&requests[0], &tie, &requests[2]});
    require(mixed[0].status == Reduction::Status::completed && mixed[1].status == Reduction::Status::completed &&
      mixed[1].cells.size() == tie.outputCellsCount() &&
      std::all_of(mixed[1].cells.begin(), mixed[1].cells.end(), [](const auto& cell) { return cell.reserved == 1; }) &&
      mixed[2].status == Reduction::Status::completed, "Batched tie lost repair flags or poisoned independent bank");
    for (size_t bank : {size_t(0), size_t(2)}) for (size_t i = 0; i < expected[bank].size(); ++i) {
      const auto& a = mixed[bank].cells[i]; const auto& b = expected[bank][i];
      require(a.valid == b.valid && bits(a.amplitude, b.amplitude) && bits(a.coherence, b.coherence) &&
        bits(a.phaseOffsetHz, b.phaseOffsetHz) && bits(a.whiteNoiseGain, b.whiteNoiseGain) &&
        a.delayMotion == b.delayMotion && a.dopplerMotion == b.dopplerMotion, "Rejected neighbour changed accepted output bits");
    }
  }
}
}
int main(int argc, char** argv) try {
  require((argc == 2 || argc == 3) && (std::string(argv[1]) == "--software" || std::string(argv[1]) == "--physical") &&
    (argc == 2 || (std::string(argv[1]) == "--physical" &&
      (std::string(argv[2]) == "--benchmark" || std::string(argv[2]) == "--spatial-wrapper-benchmark" ||
       std::string(argv[2]) == "--matched-family-cfar" || std::string(argv[2]) == "--guided-path-benchmark" || std::string(argv[2]) == "--projection-input-parity" || std::string(argv[2]) == "--projection-source-cache" || std::string(argv[2]) == "--projection-staged-cache"))),
    "Explicit --software or --physical [--benchmark|--spatial-wrapper-benchmark|--guided-path-benchmark|--projection-input-parity] required");
  auto instance = std::make_shared<blah2::Instance>();
  const auto candidate = [&] {
    if (std::string(argv[1]) == "--software") return software(*instance);
    const auto candidates = blah2::enumerate(*instance);
    require(!candidates.empty(), "Physical Vulkan qualification requires a hardware device");
    return candidates.front();
  }();
  std::cout << "coherent_device=" << candidate.properties.deviceName << std::endl;
  // Qualify the production constructor. Experimental mixed screening cannot
  // preserve every losing path's mandatory ambiguity flag and stays disabled.
  if (argc == 3 && std::string(argv[2]) == "--projection-staged-cache") {
    using Backend = blah2::VulkanCoherentReduction;
    Backend staged(instance, candidate, false, true, false, Backend::InputTransport::mapped, true,
      Backend::InputTransport::staged);
    projectionSourceCacheParity(staged, true); return 0;
  }
  // Keep projection descriptor ownership deterministic in this reduction test.
  // Explicit projection staging/cache parity is exercised separately above.
  blah2::VulkanCoherentReduction backend(instance, candidate, false, true, false,
    blah2::VulkanCoherentReduction::InputTransport::automatic, true,
    blah2::VulkanCoherentReduction::InputTransport::mapped);
  if (argc == 3 && std::string(argv[2]) == "--matched-family-cfar") {
    require(backend.matchedFamilyAvailable() && backend.matchedPeakRankAvailable(),"Matched FP64 capability unavailable");
    matchedFamilyCfarParity(backend); matchedRankParity(backend); matchedResidentParity(instance,candidate);
    blah2::Context calibration(instance,candidate,true);beam_calibration_fixture::run(calibration);
    residentRankEligibilityParity(calibration);return 0;
  }
  if (argc == 3 && std::string(argv[2]) == "--projection-source-cache") {
    projectionSourceCacheParity(backend); return 0;
  }
  if (argc == 3 && std::string(argv[2]) == "--projection-input-parity") {
    projectionInputParity(backend); return 0;
  }
  if (argc == 3 && std::string(argv[2]) == "--spatial-wrapper-benchmark") {
    spatialWrapperBenchmark(backend); return 0;
  }
  if (argc == 3 && std::string(argv[2]) == "--guided-path-benchmark") {
    blah2::VulkanCoherentReduction linear(instance, candidate, false, true, false,
      blah2::VulkanCoherentReduction::InputTransport::automatic, false);
    indexedGuideParity(backend, linear); indexedGuideBenchmark(backend, linear); return 0;
  }
  const auto startupStorage = allocationSnapshot(); const auto startupStats = backend.statistics();
  // Projection capability owns three additional descriptor backing buffers.
  // Both owners initialize storage without submitting synthetic work.
  const size_t startupBuffers = backend.spatialProjectionAvailable() ? 6u : 3u;
  std::cout << "startup_buffers=" << startupStorage.size()
    << " expected_buffers=" << startupBuffers << std::endl;
  require(startupStorage.size() == startupBuffers && startupStats.submissions == 0 && startupStats.fences == 0 &&
    startupStats.banks == 0 && startupStats.packingMilliseconds == 0 && startupStats.gpuMilliseconds == 0,
    "Kernel startup did not prepare descriptors or executed synthetic evidence");
  batched(backend);
  for (uint32_t depth : {2u, 4u, 8u}) for (bool refine : {false, true})
    for (double scale : {1., 1e-280, 1e280}) {
      auto r = fixture(3, 19, depth, refine, scale); parity(backend, r);
      if (refine) {
        for (auto& trial : r.residualPhase) for (auto& phase : trial) phase = std::conj(phase);
        parity(backend, r);
      }
    }
  // Capacity admission is independent of the SDR/site and covers the requested
  // 601x511, depth-eight grid without manufacturing duplicate source rows.
  auto maximum = fixture(601, 511, 8, false, 1, 1);
  maximum.beamCount = 12; maximum.beams.assign(maximum.samples.size(), 12); parity(backend, maximum);
  const auto retained = allocationSnapshot();
  const size_t projectionBuffers = backend.spatialProjectionAvailable() ? 3u : 0u;
  const size_t expectedRetained = (backend.inputsStaged() ? 5u : 3u) + projectionBuffers;
  std::cout << "retained_buffers=" << retained.size()
    << " expected_buffers=" << expectedRetained << std::endl;
  require(retained.size() == expectedRetained, "Coherent backend allocation ownership differs");
  // Production alternates depth and beam metadata each CPI. Smaller requests
  // must overwrite their active spans without reallocating or reading stale
  // capacity, while preserving phase/path winners against the FFTW oracle.
  for (uint32_t depth : {2u, 4u, 8u, 2u}) {
    auto request = fixture(7, 29, depth, true);
    if (depth == 4) { request.beamCount = 12; request.beams.assign(request.samples.size(), 3); }
    parity(backend, request);
    require(allocationSnapshot() == retained, "2/4/8 bank cycle reallocated retained Vulkan storage");
  }
  directFirHandoff(backend);
  matchedFamilyCfarParity(backend); matchedRankParity(backend);
  auto beams = fixture(3, 19, 8, true);
  beams.beamCount = 12; beams.beams.assign(beams.samples.size(), 7); parity(backend, beams);
  // Unknown newest/history IDs and switched beams all remove exactly their
  // supported paths; a matching beam on an unrelated source row is irrelevant.
  for (const auto& p : beams.paths) {
    beams.beams[p.source[0] + 3 + p.shift[0]] = 0;
    beams.beams[p.source[1] + 4 + p.shift[1]] = 0;
    beams.beams[p.source[7] + 5 + p.shift[7]] = 8;
  }
  parity(backend, beams);
  // Long selected-beam paths usually become incompatible before their oldest
  // age. Exercise every possible first mismatch, including the newest beam,
  // with later ages agreeing again: a rejected path must never be revived,
  // and early rejection must leave other path/cell winners unchanged.
  auto mixedBeams = fixture(9, 19, 8, true);
  mixedBeams.beamCount = 12; mixedBeams.beams.assign(mixedBeams.samples.size(), 7);
  for (const auto& p : mixedBeams.paths) {
    for (uint32_t age = 0; age < mixedBeams.depth; ++age) {
      const uint32_t column = age + 2;
      mixedBeams.beams[p.source[age] + int64_t(column) + p.shift[age]] = age ? 8 : 0;
    }
  }
  parity(backend, mixedBeams);
  auto tie = fixture(1, 3, 2, false, 1, 1); auto second = tie.paths.front(); second.delayMotion += 1;
  tie.paths.push_back(second); rejected(backend, tie);
  // A distinct source path winning by only a few ULPs must also fall back.
  auto near = fixture(1, 1, 2, false, 1, 1); second = near.paths.front(); second.delayMotion += 1;
  const auto source = near.samples;
  for (uint32_t age = 0; age < near.depth; ++age) {
    second.source[age] = near.samples.size();
    near.samples.push_back(source[age] * (1 + 8 * std::numeric_limits<double>::epsilon()));
  }
  near.paths.push_back(second); rejected(backend, near);
  auto phaseTie = fixture(1, 1, 2, true, 1, 1);
  phaseTie.paths[0].phase.fill({1, 0}); phaseTie.samples = {{1, 0}, {0, 0}}; rejected(backend, phaseTie);
  phaseTie.samples[1] = std::polar(1., std::acos(-1.) / 4 + 8 * std::numeric_limits<double>::epsilon());
  rejected(backend, phaseTie);
  auto threshold = fixture(1, 1, 2, false, 1, 1);
  threshold.minimumCoherence = 0;
  threshold.minimumCoherence = oracle(threshold).front().coherence; rejected(backend, threshold);
  auto extreme = fixture(1, 1, 2, false, 1, 1);
  extreme.samples[0] = {std::numeric_limits<double>::denorm_min(), 0}; rejected(backend, extreme);
  auto cancelled = fixture(1, 1, 2, false, 1, 1); cancelled.minimumCoherence = 0;
  cancelled.paths[0].phase.fill({1, 0}); cancelled.samples = {{1, 0}, {-1, 1e-160}}; rejected(backend, cancelled);
  auto overflow = fixture(1, 1, 2, false, 1, 1);
  overflow.paths[0].phase.fill({1, 0}); overflow.samples.assign(2, {std::numeric_limits<double>::max(), 0}); rejected(backend, overflow);
  auto invalid = fixture(1, 1, 2, false, 1, 1); invalid.abi = 0; std::vector<Reduction::Cell> untouched(1);
  require(backend.execute(invalid, untouched) == Reduction::Status::unsupported, "Invalid ABI accepted");
  require(backend.exactFloat64Available(), "Numerical rejection disabled the FP64 capability");
  exactBoundaries(backend);
  transformBinsAndTies(backend);
  compactReadback(backend);
  {
    blah2::VulkanCoherentReduction linear(instance, candidate, false, true, false,
      blah2::VulkanCoherentReduction::InputTransport::automatic, false);
    indexedGuideParity(backend, linear);
  }
  blah2::VulkanCoherentReduction unpruned(instance, candidate, false, false, false);
  divisionPruningParity(backend, unpruned);
  // llvmpipe is permitted to flush FP64 subnormals. Keep serial/parallel
  // bitwise parity unconditional, and require winner-only subnormal repair on
  // the production physical qualification where the value is preserved.
  {
    blah2::VulkanCoherentReduction parallel(instance, candidate, false, true, true);
    parallelPathParity(parallel, unpruned, std::string(argv[1]) == "--physical");
  }
  inputTransportParity(instance, candidate);
  fractionalSpatialParity(backend);
  if (argc == 3) benchmark(backend);
  std::cout << "Coherent radix-2 FP64 Vulkan/FFTW parity, direct fallback, and mandatory repair flags passed\n";
  return 0;
} catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
