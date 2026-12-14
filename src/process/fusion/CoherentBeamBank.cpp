#include "CoherentBeamBank.h"
#include "process/ambiguity/ResidentFusionWeights.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace
{
constexpr double SPEED_OF_LIGHT = 299792458.0;
constexpr double TWO_PI = 6.283185307179586476925286766559;
}

CoherentBeamBank::CoherentBeamBank(const Config& config)
  : waveNumber_(TWO_PI * config.frequencyHz / SPEED_OF_LIGHT),
    directPathAzimuthRad_(config.directPathAzimuthRad),
    directPathNullDb_(config.directPathNullDb),
    positionsM_(config.positionsM),
    measuredResponses_(config.measuredResponses),
    measuredDirectResponse_(config.measuredDirectResponse)
{
  if (!std::isfinite(config.frequencyHz) || config.frequencyHz <= 0)
    throw std::invalid_argument("Coherent fusion requires a positive RF frequency");
  if (config.beams < 4 || config.beams > 360)
    throw std::invalid_argument("Coherent fusion beam count must be from 4 through 360");
  if (config.positionsM.empty() || config.positionsM.size() > 8)
    throw std::invalid_argument("Coherent fusion requires from one through eight antenna positions");
  if (!std::isfinite(config.directPathAzimuthRad))
    throw std::invalid_argument("Coherent fusion direct-path azimuth must be finite");
  if (!std::isfinite(config.directPathNullDb) || config.directPathNullDb < 0 ||
      config.directPathNullDb > 40)
    throw std::invalid_argument("Coherent fusion direct-path null must be from 0 through 40 dB");
  if (!measuredResponses_.empty())
  {
    const uint64_t expected = uint64_t(config.beams) * config.positionsM.size();
    if (expected != measuredResponses_.size())
      throw std::invalid_argument("Coherent fusion measured manifold dimensions do not match the beam bank");
    if (measuredDirectResponse_.size() != config.positionsM.size())
      throw std::invalid_argument("Coherent fusion measured direct-anchor dimensions do not match the array");
    for (const auto response : measuredResponses_)
      if (!std::isfinite(response.real()) || !std::isfinite(response.imag()) ||
          !(std::norm(response) > 1e-12))
        throw std::invalid_argument("Coherent fusion measured manifold contains a nonfinite or zero response");
    for (const auto response : measuredDirectResponse_)
      if (!std::isfinite(response.real()) || !std::isfinite(response.imag()) ||
          !(std::norm(response) > 1e-12))
        throw std::invalid_argument("Coherent fusion measured direct anchor contains a nonfinite or zero response");
  }
  else if (!measuredDirectResponse_.empty())
    throw std::invalid_argument("Coherent fusion direct anchor requires a measured manifold");

  const double normalization = 1.0 / std::sqrt(double(config.positionsM.size()));
  weights_.resize(config.beams);
  physicalSteering_.resize(config.beams);
  flatWeights_.resize(std::size_t(config.beams) * config.positionsM.size());
  directPathSteering_.resize(config.positionsM.size());
  const double directX = std::cos(directPathAzimuthRad_);
  const double directY = std::sin(directPathAzimuthRad_);
  for (std::size_t channel = 0; channel < config.positionsM.size(); ++channel)
  {
    const auto& position = config.positionsM[channel];
    for (double coordinate : position)
      if (!std::isfinite(coordinate))
        throw std::invalid_argument("Coherent fusion antenna positions must be finite");
    const double dpPhase = waveNumber_ * (position[0] * directX + position[1] * directY);
    directPathSteering_[channel] = normalization * std::polar(1.0, -dpPhase);
  }
  for (uint32_t beam = 0; beam < config.beams; ++beam)
  {
    const double azimuth = TWO_PI * double(beam) / double(config.beams);
    const double ux = std::cos(azimuth);
    const double uy = std::sin(azimuth);
    auto& weights = weights_[beam];
    auto& phys = physicalSteering_[beam];
    weights.reserve(config.positionsM.size());
    phys.reserve(config.positionsM.size());
    for (std::size_t channel = 0; channel < config.positionsM.size(); ++channel)
    {
      const auto& position = config.positionsM[channel];
      const double phase = waveNumber_ * (position[0] * ux + position[1] * uy);
      const auto w = normalization * std::polar(1.0, phase);
      weights.push_back(w);
      phys.push_back(std::conj(w));
      flatWeights_[std::size_t(beam) * config.positionsM.size() + channel] = w;
    }
  }
}

std::complex<double> CoherentBeamBank::idealRelativeResponse(size_t channel,
  double targetX,double targetY,double directX,double directY) const {
  const auto& position=positionsM_[channel];
  const double phase=waveNumber_*(position[0]*(targetX-directX)+position[1]*(targetY-directY));
  return std::polar(1.0,-phase);
}

CoherentBeamBank::CalibrationRecipe CoherentBeamBank::calibrationRecipe() const {
  CalibrationRecipe recipe;
  recipe.beams=uint32_t(weights_.size());recipe.channels=uint32_t(positionsM_.size());
  recipe.nullFraction=1.0-std::pow(10.0,-directPathNullDb_/20.0);
  recipe.direct=measuredDirectResponse_;
  if(!measuredResponses_.empty()){recipe.target=measuredResponses_;return recipe;}
  recipe.idealDirect.reserve(recipe.channels);
  recipe.target.reserve(size_t(recipe.beams)*recipe.channels);
  const double directX=std::cos(directPathAzimuthRad_),directY=std::sin(directPathAzimuthRad_);
  for(uint32_t channel=0;channel<recipe.channels;++channel){
    const auto& position=positionsM_[channel];
    recipe.idealDirect.push_back(std::polar(
      1.0,-waveNumber_*(position[0]*directX+position[1]*directY)));
  }
  for(uint32_t beam=0;beam<recipe.beams;++beam) {
    const double angle=TWO_PI*double(beam)/double(recipe.beams);
    const double x=std::cos(angle),y=std::sin(angle);
    for(uint32_t channel=0;channel<recipe.channels;++channel)
      recipe.target.push_back(idealRelativeResponse(channel,x,y,directX,directY));
  }
  return recipe;
}

void CoherentBeamBank::calibrate(
  const std::vector<std::complex<double>>& directPathWeights,
  const double* channelScale)
{
  if (directPathWeights.size() != positionsM_.size())
    throw std::invalid_argument("Coherent calibration channel count does not match antenna geometry");
  double norm = 0;
  for (const auto weight : directPathWeights)
  {
    if (!std::isfinite(weight.real()) || !std::isfinite(weight.imag()))
      throw std::invalid_argument("Coherent calibration weights must be finite");
    norm += std::norm(weight);
  }
  if (!(norm > 0) || !std::isfinite(norm))
    throw std::invalid_argument("Coherent calibration weights have zero norm");
  const double directX = std::cos(directPathAzimuthRad_);
  const double directY = std::sin(directPathAzimuthRad_);
  const double nullFraction = 1.0 - std::pow(10.0, -directPathNullDb_ / 20.0);
  const bool multipathGuard = measuredResponses_.empty() &&
    blah2::resident_fusion::directPathMultipathCorrupted(
      directPathWeights.data(), uint32_t(positionsM_.size()));
  const auto globalPhase = multipathGuard
    ? blah2::resident_fusion::dominantReferencePhase(
        directPathWeights.data(), uint32_t(positionsM_.size()))
    : std::complex<double>(1.0, 0.0);
  std::array<std::complex<double>, 8> directAnchor{};
  double directAnchorNorm = 0.0;
  for (std::size_t channel = 0; channel < positionsM_.size(); ++channel)
  {
    if (multipathGuard)
    {
      const auto& position = positionsM_[channel];
      directAnchor[channel] = globalPhase * std::polar(
        1.0, -waveNumber_ * (position[0] * directX + position[1] * directY));
    }
    else
      directAnchor[channel] = directPathWeights[channel];
    directAnchorNorm += std::norm(directAnchor[channel]);
  }
  const double invDirectAnchorNorm = 1.0 / std::sqrt(directAnchorNorm);
  directPathSteering_.resize(positionsM_.size());
  for (std::size_t channel = 0; channel < positionsM_.size(); ++channel)
    directPathSteering_[channel] = directAnchor[channel] * invDirectAnchorNorm;

  for (std::size_t beam = 0; beam < weights_.size(); ++beam)
  {
    const double azimuth = TWO_PI * double(beam) / double(weights_.size());
    const double targetX = std::cos(azimuth);
    const double targetY = std::sin(azimuth);
    std::vector<std::complex<double>> steering(positionsM_.size());
    if (measuredResponses_.empty())
    {
      for (std::size_t channel = 0; channel < positionsM_.size(); ++channel)
      {
        steering[channel] = directAnchor[channel] * idealRelativeResponse(
          channel,targetX,targetY,directX,directY);
      }
    }
    else
    {
      double steeringNorm = 0;
      for (std::size_t channel = 0; channel < positionsM_.size(); ++channel)
      {
        const auto target = measuredResponses_[beam * positionsM_.size() + channel];
        const auto direct = measuredDirectResponse_[channel];
        steering[channel] = directPathWeights[channel] * target / direct;
        steeringNorm += std::norm(steering[channel]);
      }
      if (!(steeringNorm > 0) || !std::isfinite(steeringNorm))
        throw std::invalid_argument("Coherent fusion measured steering has zero norm");
      const double steeringScale = std::sqrt(norm / steeringNorm);
      for (std::size_t channel = 0; channel < positionsM_.size(); ++channel)
      {
        steering[channel] *= steeringScale;
      }
    }
    std::array<std::complex<double>, 8> residentSteering{};
    std::array<double, 8> unity{};
    for (std::size_t channel = 0; channel < positionsM_.size(); ++channel)
    {
      residentSteering[channel] = steering[channel];
      unity[channel] = 1.0;
    }
    const auto physical = blah2::resident_fusion::calibratedWeights(
      residentSteering, uint32_t(positionsM_.size()), directAnchor.data(),
      channelScale ? channelScale : unity.data(), 0.0, channelScale != nullptr);
    const auto calibrated = blah2::resident_fusion::calibratedWeights(
      residentSteering, uint32_t(positionsM_.size()), directAnchor.data(),
      channelScale ? channelScale : unity.data(), nullFraction, channelScale != nullptr);
    for (std::size_t channel = 0; channel < positionsM_.size(); ++channel)
    {
      physicalSteering_[beam][channel] = physical[channel];
      const auto w = std::conj(calibrated[channel]);
      weights_[beam][channel] = w;
      flatWeights_[std::size_t(beam) * positionsM_.size() + channel] = w;
    }
  }
}

std::optional<std::complex<double>> CoherentBeamBank::selectedReferenceGauge(
  const std::vector<std::complex<double>>& directPathWeights, uint32_t anchorIndex)
{
  if (anchorIndex >= directPathWeights.size()) return std::nullopt;
  const auto anchor = directPathWeights[anchorIndex];
  const double magnitude = std::abs(anchor);
  if (!std::isfinite(anchor.real()) || !std::isfinite(anchor.imag()) ||
      !std::isfinite(magnitude) || magnitude <= 1e-12) return std::nullopt;
  return anchor / magnitude;
}

std::unique_ptr<Map<std::complex<double>>> CoherentBeamBank::process(
  const std::vector<Map<std::complex<double>> *>& maps) const
{
  if (maps.empty() || maps.front() == nullptr || maps.size() != weights_.front().size())
    throw std::invalid_argument("Coherent fusion map count does not match antenna geometry");
  const uint32_t rows = maps.front()->get_nRows();
  const uint32_t columns = maps.front()->get_nCols();
  auto fused = std::make_unique<Map<std::complex<double>>>(rows, columns);
  process_into(maps, *fused);
  return fused;
}

void CoherentBeamBank::process_into(
  const std::vector<Map<std::complex<double>> *>& maps,
  Map<std::complex<double>>& fused, std::vector<uint32_t>* selectedBeams,
  Map<std::complex<double>>* selectedComplex) const
{
  processSelected(maps, fused, selectedBeams, false, selectedComplex);
}

void CoherentBeamBank::process_coherent_into(
  const std::vector<Map<std::complex<double>> *>& maps,
  Map<std::complex<double>>& fused, std::vector<uint32_t>* selectedBeams) const
{
  if (!selectedBeams)
    throw std::invalid_argument("Complex projection requires selected beam identity");
  processSelected(maps, fused, selectedBeams, true);
}

void CoherentBeamBank::processSelected(
  const std::vector<Map<std::complex<double>> *>& maps,
  Map<std::complex<double>>& fused, std::vector<uint32_t>* selectedBeams,
  bool preservePhase, Map<std::complex<double>>* selectedComplex) const
{
  if (maps.empty() || maps.front() == nullptr || maps.size() != weights_.front().size())
    throw std::invalid_argument("Coherent fusion map count does not match antenna geometry");
  const uint32_t rows = maps.front()->get_nRows();
  const uint32_t columns = maps.front()->get_nCols();
  if (fused.get_nRows() != rows || fused.get_nCols() != columns)
    throw std::invalid_argument("Fused ambiguity-map dimensions do not match");
  if (selectedComplex && (!selectedBeams || selectedComplex == &fused ||
      selectedComplex->get_nRows() != rows || selectedComplex->get_nCols() != columns))
    throw std::invalid_argument("Selected complex projection requires separate matching storage and beam identity");
  for (auto *map : maps)
    if (!map || map->get_nRows() != rows || map->get_nCols() != columns ||
        ((preservePhase || selectedComplex) && (map->delay != maps.front()->delay ||
          map->doppler != maps.front()->doppler)))
      throw std::invalid_argument("Ambiguity-map dimensions do not match");
  fused.delay = maps.front()->delay;
  fused.doppler = maps.front()->doppler;
  if (selectedComplex) { selectedComplex->delay = fused.delay; selectedComplex->doppler = fused.doppler; }
  if (selectedBeams) selectedBeams->assign(uint64_t(rows) * columns, 0);

  const std::size_t nCh = maps.size();
  const uint32_t nBeams = uint32_t(weights_.size());
  const auto* flatWeights = flatWeights_.data();
  const std::complex<double>* rowPtrs[8];
  double vr[8], vi[8];
  for (uint32_t row = 0; row < rows; ++row)
  {
    for (std::size_t channel = 0; channel < nCh; ++channel)
      rowPtrs[channel] = maps[channel]->data[row].data();
    auto* fusedRow = fused.data[row].data();
    auto* selectedRow = selectedComplex ? selectedComplex->data[row].data() : nullptr;
    uint32_t* beamRow = selectedBeams ? (selectedBeams->data() + uint64_t(row) * columns) : nullptr;
    for (uint32_t column = 0; column < columns; ++column)
    {
      for (std::size_t channel = 0; channel < nCh; ++channel)
      {
        vr[channel] = rowPtrs[channel][column].real();
        vi[channel] = rowPtrs[channel][column].imag();
      }
      double bestPower = -1;
      uint32_t bestBeam = 0;
      std::complex<double> bestValue{};
      for (uint32_t beam = 0; beam < nBeams; ++beam)
      {
        const auto* weights = flatWeights + std::size_t(beam) * nCh;
        double accR = 0.0;
        double accI = 0.0;
        for (std::size_t channel = 0; channel < nCh; ++channel)
        {
          const double wr = weights[channel].real();
          const double wi = weights[channel].imag();
          accR += wr * vr[channel] - wi * vi[channel];
          accI += wr * vi[channel] + wi * vr[channel];
        }
        const double power = accR * accR + accI * accI;
        if (!std::isfinite(power))
          throw std::runtime_error("Coherent fusion produced non-finite beam power");
        if (power > bestPower)
        { bestPower = power; bestValue = {accR, accI}; bestBeam = beam + 1; }
      }
      // The accepted detector projection remains real nonnegative amplitude.
      // Only the explicit offline projection retains the selected phasor.
      fusedRow[column] = preservePhase ? bestValue :
        std::complex<double>{std::sqrt(bestPower), 0};
      if (selectedRow) selectedRow[column] = bestValue;
      if (beamRow) beamRow[column] = bestBeam;
    }
  }
}

std::vector<double> CoherentBeamBank::powerBankAt(
  const std::vector<Map<std::complex<double>> *>& maps,
  uint32_t row, uint32_t column) const
{
  if (maps.empty() || maps.size() != weights_.front().size())
    throw std::invalid_argument("Coherent fusion map count does not match antenna geometry");
  if (row >= maps.front()->get_nRows() || column >= maps.front()->get_nCols())
    throw std::out_of_range("Coherent fusion cell is outside the ambiguity map");
  for (auto* map : maps)
    if (!map || map->get_nRows() != maps.front()->get_nRows() ||
        map->get_nCols() != maps.front()->get_nCols())
      throw std::invalid_argument("Ambiguity-map dimensions do not match");
  std::vector<std::complex<double>> channels;
  channels.reserve(maps.size());
  for (auto* map : maps) channels.push_back(map->data[row][column]);
  return powerBank(channels);
}

std::vector<double> CoherentBeamBank::powerBank(
  const std::vector<std::complex<double>>& channels) const
{
  const auto complex = complexBank(channels);
  std::vector<double> powers;
  powers.reserve(complex.size());
  for (const auto value : complex) powers.push_back(std::norm(value));
  return powers;
}

std::vector<std::complex<double>> CoherentBeamBank::complexBank(
  const std::vector<std::complex<double>>& channels) const
{
  if (channels.size() != weights_.front().size())
    throw std::invalid_argument("Coherent fusion channel vector does not match antenna geometry");
  std::vector<std::complex<double>> values;
  values.reserve(weights_.size());
  for (const auto& weights : weights_)
  {
    std::complex<double> beamValue{0, 0};
    for (std::size_t channel = 0; channel < channels.size(); ++channel)
      beamValue += weights[channel] * channels[channel];
    const double power = std::norm(beamValue);
    if (!std::isfinite(power))
      throw std::runtime_error("Coherent fusion produced non-finite beam power");
    values.push_back(beamValue);
  }
  return values;
}

namespace
{

// Pure FP64 Hermitian Cholesky factorization R = L * L^H for n <= 8.
bool choleskyHermitian(const std::complex<double> (&r)[8][8],
  std::complex<double> (&l)[8][8], std::size_t n)
{
  for (std::size_t i = 0; i < n; ++i)
  {
    for (std::size_t j = 0; j < n; ++j) l[i][j] = {0.0, 0.0};
    for (std::size_t j = 0; j <= i; ++j)
    {
      std::complex<double> sum = r[i][j];
      for (std::size_t k = 0; k < j; ++k)
        sum -= l[i][k] * std::conj(l[j][k]);
      if (i == j)
      {
        const double diag = sum.real();
        if (!std::isfinite(diag) || diag <= 1e-18) return false;
        l[i][j] = {std::sqrt(diag), 0.0};
      }
      else
      {
        l[i][j] = sum / l[j][j].real();
        if (!std::isfinite(l[i][j].real()) || !std::isfinite(l[i][j].imag())) return false;
      }
    }
  }
  return true;
}

// Solve (L * L^H) * x = b for n <= 8.
void choleskySolve(const std::complex<double> (&l)[8][8],
  const std::complex<double> (&b)[8], std::complex<double> (&x)[8], std::size_t n)
{
  std::complex<double> y[8]{};
  for (std::size_t i = 0; i < n; ++i)
  {
    std::complex<double> sum = b[i];
    for (std::size_t k = 0; k < i; ++k) sum -= l[i][k] * y[k];
    y[i] = sum / l[i][i].real();
  }
  for (std::size_t rev = n; rev > 0; --rev)
  {
    const std::size_t i = rev - 1;
    std::complex<double> sum = y[i];
    for (std::size_t k = i + 1; k < n; ++k) sum -= std::conj(l[k][i]) * x[k];
    x[i] = sum / l[i][i].real();
  }
}

bool buildLoadedCovariance(
  const std::vector<Map<std::complex<double>> *>& maps,
  uint32_t row, uint32_t column,
  const CoherentBeamBank::MvdrConfig& mvdr,
  std::complex<double> (&chol)[8][8])
{
  const std::size_t nCh = maps.size();
  const int rows = int(maps.front()->get_nRows());
  const int cols = int(maps.front()->get_nCols());
  const int g = int(mvdr.guardRadius);
  const int tr = int(mvdr.trainingRadius);
  if (tr <= g || !std::isfinite(mvdr.diagonalLoading) || mvdr.diagonalLoading < 0.0)
    return false;

  std::complex<double> cov[8][8]{};
  uint32_t count = 0;
  for (int dr = -tr; dr <= tr; ++dr)
  {
    const int rr = int(row) + dr;
    if (rr < 0 || rr >= rows) continue;
    for (int dc = -tr; dc <= tr; ++dc)
    {
      if (std::max(std::abs(dr), std::abs(dc)) <= g) continue;
      const int cc = int(column) + dc;
      if (cc < 0 || cc >= cols) continue;
      std::complex<double> x[8];
      bool finiteSample = true;
      for (std::size_t c = 0; c < nCh; ++c)
      {
        x[c] = maps[c]->data[uint32_t(rr)][uint32_t(cc)];
        if (!std::isfinite(x[c].real()) || !std::isfinite(x[c].imag()))
        { finiteSample = false; break; }
      }
      if (!finiteSample) continue;
      for (std::size_t i = 0; i < nCh; ++i)
        for (std::size_t j = 0; j <= i; ++j)
          cov[i][j] += x[i] * std::conj(x[j]);
      ++count;
    }
  }
  if (count < nCh) return false;
  const double invCount = 1.0 / double(count);
  double trace = 0.0;
  for (std::size_t i = 0; i < nCh; ++i)
  {
    for (std::size_t j = 0; j <= i; ++j)
    {
      cov[i][j] *= invCount;
      if (j < i) cov[j][i] = std::conj(cov[i][j]);
    }
    cov[i][i] = {cov[i][i].real(), 0.0};
    trace += cov[i][i].real();
  }
  if (!std::isfinite(trace) || !(trace > 0.0)) return false;
  const double load = std::max(1e-12, mvdr.diagonalLoading * (trace / double(nCh)));
  for (std::size_t i = 0; i < nCh; ++i) cov[i][i] += std::complex<double>{load, 0.0};
  return choleskyHermitian(cov, chol, nCh);
}

// Compute multiply-then-sum white-noise conventional beam weights matching
// evaluateWhiteNoiseBeam: y = sum_c outMultWeights[c] * x[c], obeying the exact
// direct-path null bound |w_b^H a_dp| <= g_dp * G_dp(I) = g_dp.
void computeWhiteNoiseBeamWeights(
  const std::vector<std::complex<double>>& physSteering,
  const std::vector<std::complex<double>>& fallbackWeights,
  const std::complex<double> (&aDp)[8],
  bool hasDirectNull,
  double directGain,
  std::size_t nCh,
  std::complex<double> (&outMultWeights)[8])
{
  if (hasDirectNull)
  {
    std::complex<double> alpha{0.0, 0.0}; // a_dp^H * a_b
    for (std::size_t c = 0; c < nCh; ++c)
      alpha += std::conj(aDp[c]) * physSteering[c];
    const double nullFrac = 1.0 - directGain;
    for (std::size_t c = 0; c < nCh; ++c)
    {
      const std::complex<double> w = physSteering[c] - nullFrac * alpha * aDp[c];
      outMultWeights[c] = std::conj(w);
    }
    return;
  }
  for (std::size_t c = 0; c < nCh; ++c) outMultWeights[c] = fallbackWeights[c];
}

// White-noise conventional beam fallback obeying the exact direct-path null
// bound |w_b^H a_dp| <= g_dp * G_dp(I) = g_dp (even if Cholesky failed or the
// bank was not calibrated).
std::complex<double> evaluateWhiteNoiseBeam(
  const std::complex<double> (&x)[8],
  const std::vector<std::complex<double>>& physSteering,
  const std::vector<std::complex<double>>& fallbackWeights,
  const std::complex<double> (&aDp)[8],
  bool hasDirectNull,
  double directGain,
  std::size_t nCh)
{
  std::complex<double> multW[8]{};
  computeWhiteNoiseBeamWeights(
    physSteering, fallbackWeights, aDp, hasDirectNull, directGain, nCh, multW);
  std::complex<double> val{0.0, 0.0};
  for (std::size_t c = 0; c < nCh; ++c) val += multW[c] * x[c];
  return val;
}

struct BeamMvdrStats
{
  double g11 = 0.0;
  std::complex<double> g12{0.0, 0.0};
  std::complex<double> nB{0.0, 0.0};
  std::complex<double> alpha{0.0, 0.0};
  bool valid = false;
};

BeamMvdrStats computeBeamMvdrStats(
  const std::complex<double> (&chol)[8][8],
  const std::complex<double> (&x)[8],
  const std::vector<std::complex<double>>& physSteering,
  const std::complex<double> (&aDp)[8],
  const std::complex<double> (&vDp)[8],
  bool hasDirectNull,
  std::size_t nCh)
{
  BeamMvdrStats st;
  std::complex<double> a[8]{}, v[8]{};
  for (std::size_t c = 0; c < nCh; ++c) a[c] = physSteering[c];
  choleskySolve(chol, a, v, nCh);

  std::complex<double> g11C{0.0, 0.0};
  std::complex<double> nB{0.0, 0.0};
  for (std::size_t c = 0; c < nCh; ++c)
  {
    g11C += std::conj(a[c]) * v[c];
    nB += std::conj(v[c]) * x[c];
  }
  const double g11 = g11C.real();
  if (!std::isfinite(g11) || !(g11 > 1e-18)) return st;

  st.g11 = g11;
  st.nB = nB;
  if (hasDirectNull)
  {
    std::complex<double> g12{0.0, 0.0};
    std::complex<double> alpha{0.0, 0.0}; // a_dp^H * a_b
    for (std::size_t c = 0; c < nCh; ++c)
    {
      g12 += std::conj(a[c]) * vDp[c];
      alpha += std::conj(aDp[c]) * a[c];
    }
    st.g12 = g12;
    st.alpha = alpha;
  }
  st.valid = true;
  return st;
}

struct LcmvConstraintSolution
{
  bool useFallback = true;
  bool singleVector = false;
  double scale = 0.0;
  std::complex<double> c1{0.0, 0.0}; // conj(lambda1) / sqrt(sigmaSq)
  std::complex<double> c2{0.0, 0.0}; // conj(lambda2) / sqrt(sigmaSq)
};

// Solve the LCMV/MVDR linear constraint C^H w = f (preserving exact
// distortionless target phase w^H a_b = 1 for any R) and colored-noise AMF
// direct-path amplitude cap |w_tilde_b^H a_dp| <= M_max = g_dp * G_dp_ref(R)
// where G_dp_ref(R) = max_b |a_b^H R^{-1} a_dp| / sqrt(a_b^H R^{-1} a_b) <= sqrt(g22),
// guaranteeing >= directPathNullDb bank-output suppression for any Hermitian R
// and any direct-path azimuth (on-grid or off-grid).
LcmvConstraintSolution solveLcmvConstraint(
  const BeamMvdrStats& st,
  double g22,
  bool hasDirectNull,
  double directGain,
  double refDpGainSq,
  std::size_t nCh)
{
  LcmvConstraintSolution sol;
  if (!st.valid) return sol;

  const double g11 = st.g11;
  if (!hasDirectNull)
  {
    sol.useFallback = false;
    sol.singleVector = true;
    sol.scale = 1.0 / std::sqrt(g11);
    return sol;
  }

  const std::complex<double> g12 = st.g12;
  const std::complex<double> alpha = st.alpha;
  const double det = g11 * g22 - std::norm(g12);
  const bool collinear = (nCh < 2) || !std::isfinite(g22) || !(g22 > 1e-18) ||
    !std::isfinite(det) || (det <= 1e-8 * g11 * g22) ||
    (1.0 - std::norm(alpha) <= 1e-8);
  if (collinear)
  {
    // Exact collinear AMF: |w_tilde^H a_dp| = g_dp * |g12| / sqrt(g11) <= g_dp * sqrt(refDpGainSq) = M_max.
    sol.useFallback = false;
    sol.singleVector = true;
    sol.scale = directGain / std::sqrt(g11);
    return sol;
  }

  // Enforce |w_tilde_b(beta)^H a_dp| = |beta| / sqrt(w_b(beta)^H R w_b(beta)) <= M_max
  // while keeping w_b(beta)^H a_b = 1 + 0j (exact distortionless target phase).
  const double mMaxSq = directGain * directGain * refDpGainSq;
  const std::complex<double> f1{1.0, 0.0};
  const std::complex<double> beta0 = directGain * alpha;
  const double beta0NormSq = std::norm(beta0);

  std::complex<double> f2 = beta0;
  // For C^H w(beta) = [1, beta]^T:
  //   w(beta)^H R w(beta) = (g22 - 2*Re(g12*beta) + g11*|beta|^2) / det.
  const double reG12Beta0 = (g12 * beta0).real();
  const double sigmaSqNominal = (g22 - 2.0 * reG12Beta0 + g11 * beta0NormSq) / det;
  if (beta0NormSq > 0.0 && (!std::isfinite(sigmaSqNominal) || beta0NormSq > mMaxSq * sigmaSqNominal))
  {
    if (!(mMaxSq > 0.0))
    {
      f2 = {0.0, 0.0};
    }
    else
    {
      // Scale beta = tau * beta0, tau in [0, 1), solving:
      //   |tau * beta0|^2 = M_max^2 * w(tau * beta0)^H R w(tau * beta0)
      //   <=> q2 * tau^2 + q1 * tau + q0 = 0
      // with q0 < 0 and q2 + q1 + q0 > 0, guaranteeing a unique root in (0, 1).
      const double q2 = beta0NormSq * (det - mMaxSq * g11);
      const double q1 = 2.0 * mMaxSq * reG12Beta0;
      const double q0 = -mMaxSq * g22;
      const double disc = std::max(0.0, q1 * q1 - 4.0 * q2 * q0);
      const double sqrtDisc = std::sqrt(disc);
      double tau = 0.0;
      if (q1 >= 0.0)
      {
        const double denom = q1 + sqrtDisc;
        if (denom > 0.0) tau = (-2.0 * q0) / denom;
      }
      else if (q2 > 0.0)
      {
        tau = (-q1 + sqrtDisc) / (2.0 * q2);
      }
      if (!std::isfinite(tau) || tau < 0.0 || tau >= 1.0) tau = 0.0;
      f2 = tau * beta0;
    }
  }

  const std::complex<double> lambda1 = (g22 * f1 - g12 * f2) / det;
  const std::complex<double> lambda2 = (-std::conj(g12) * f1 + g11 * f2) / det;
  const double sigmaSq = (std::conj(f1) * lambda1 + std::conj(f2) * lambda2).real();
  if (!std::isfinite(sigmaSq) || !(sigmaSq > 1e-18)) return sol;
  // Defensive post-check: if extreme numerical ill-conditioning ever exceeds
  // M_max, clamp to exact hard null f2 = 0 (zero direct-path response, exact
  // distortionless target phase w^H a_b = 1).
  if (std::norm(f2) > mMaxSq * sigmaSq * (1.0 + 1e-9))
  {
    const std::complex<double> l1Zero{g22 / det, 0.0};
    const std::complex<double> l2Zero = -std::conj(g12) / det;
    const double sigmaSqZero = g22 / det;
    if (!std::isfinite(sigmaSqZero) || !(sigmaSqZero > 1e-18)) return sol;
    const double invSigmaZero = 1.0 / std::sqrt(sigmaSqZero);
    sol.useFallback = false;
    sol.singleVector = false;
    sol.c1 = std::conj(l1Zero) * invSigmaZero;
    sol.c2 = std::conj(l2Zero) * invSigmaZero;
    return sol;
  }
  const double invSigma = 1.0 / std::sqrt(sigmaSq);
  sol.useFallback = false;
  sol.singleVector = false;
  sol.c1 = std::conj(lambda1) * invSigma;
  sol.c2 = std::conj(lambda2) * invSigma;
  return sol;
}

// Evaluate one LCMV/MVDR beam from precomputed per-beam Cholesky statistics.
std::complex<double> evaluateLcmvBeamFromStats(
  const BeamMvdrStats& st,
  const std::complex<double> (&x)[8],
  const std::vector<std::complex<double>>& physSteering,
  const std::vector<std::complex<double>>& fallbackWeights,
  const std::complex<double> (&aDp)[8],
  double g22,
  std::complex<double> nDp,
  bool hasDirectNull,
  double directGain,
  double refDpGainSq,
  std::size_t nCh)
{
  const LcmvConstraintSolution sol = solveLcmvConstraint(
    st, g22, hasDirectNull, directGain, refDpGainSq, nCh);
  if (sol.useFallback)
  {
    std::complex<double> val = evaluateWhiteNoiseBeam(
      x, physSteering, fallbackWeights, aDp, hasDirectNull, directGain, nCh);
    if (hasDirectNull && std::isfinite(refDpGainSq) && refDpGainSq > 0.0)
      val *= std::sqrt(refDpGainSq);
    return val;
  }
  if (sol.singleVector)
    return sol.scale * st.nB;
  return sol.c1 * st.nB + sol.c2 * nDp;
}

// Compute the exact multiply-then-sum weight vector m[0..nCh-1] (so
// y = sum_c m[c] * x[c] matches evaluateLcmvBeamFromStats identically).
// Returns true if adaptive LCMV/MVDR weights were formed, false if it fell
// back to white-noise conventional beam weights.
bool computeLcmvBeamWeightsFromStats(
  const BeamMvdrStats& st,
  const std::complex<double> (&chol)[8][8],
  const std::vector<std::complex<double>>& physSteering,
  const std::vector<std::complex<double>>& fallbackWeights,
  const std::complex<double> (&aDp)[8],
  const std::complex<double> (&vDp)[8],
  double g22,
  bool hasDirectNull,
  double directGain,
  double refDpGainSq,
  std::size_t nCh,
  std::complex<double> (&outMultWeights)[8])
{
  const LcmvConstraintSolution sol = solveLcmvConstraint(
    st, g22, hasDirectNull, directGain, refDpGainSq, nCh);
  if (sol.useFallback)
  {
    computeWhiteNoiseBeamWeights(
      physSteering, fallbackWeights, aDp, hasDirectNull, directGain, nCh, outMultWeights);
    if (hasDirectNull && std::isfinite(refDpGainSq) && refDpGainSq > 0.0)
    {
      const double scale = std::sqrt(refDpGainSq);
      for (std::size_t c = 0; c < nCh; ++c) outMultWeights[c] *= scale;
    }
    return false;
  }

  std::complex<double> a[8]{}, v[8]{};
  for (std::size_t c = 0; c < nCh; ++c) a[c] = physSteering[c];
  choleskySolve(chol, a, v, nCh);

  if (sol.singleVector)
  {
    for (std::size_t c = 0; c < nCh; ++c)
      outMultWeights[c] = sol.scale * std::conj(v[c]);
    return true;
  }
  for (std::size_t c = 0; c < nCh; ++c)
    outMultWeights[c] = sol.c1 * std::conj(v[c]) + sol.c2 * std::conj(vDp[c]);
  return true;
}

} // namespace

void CoherentBeamBank::process_mvdr_coherent_into(
  const std::vector<Map<std::complex<double>> *>& maps,
  const MvdrConfig& mvdr,
  Map<std::complex<double>>& fused,
  std::vector<uint32_t>* selectedBeams,
  Map<std::complex<double>>* selectedComplex,
  bool preservePhase) const
{
  if (maps.empty() || maps.front() == nullptr || maps.size() != weights_.front().size())
    throw std::invalid_argument("Coherent fusion map count does not match antenna geometry");
  const uint32_t rows = maps.front()->get_nRows();
  const uint32_t columns = maps.front()->get_nCols();
  if (fused.get_nRows() != rows || fused.get_nCols() != columns)
    throw std::invalid_argument("Fused ambiguity-map dimensions do not match");
  if (selectedComplex && (!selectedBeams || selectedComplex == &fused ||
      selectedComplex->get_nRows() != rows || selectedComplex->get_nCols() != columns))
    throw std::invalid_argument("Selected complex projection requires separate matching storage and beam identity");
  for (auto* map : maps)
    if (!map || map->get_nRows() != rows || map->get_nCols() != columns)
      throw std::invalid_argument("Ambiguity-map dimensions do not match");

  fused.delay = maps.front()->delay;
  fused.doppler = maps.front()->doppler;
  if (selectedComplex) { selectedComplex->delay = fused.delay; selectedComplex->doppler = fused.doppler; }
  if (selectedBeams) selectedBeams->assign(uint64_t(rows) * columns, 0);

  const std::size_t nCh = maps.size();
  const uint32_t nBeams = uint32_t(weights_.size());
  const bool hasDirectNull = directPathNullDb_ > 0.0;
  const double directGain = hasDirectNull ? std::pow(10.0, -directPathNullDb_ / 20.0) : 1.0;
  std::complex<double> aDp[8]{};
  for (std::size_t c = 0; c < nCh; ++c) aDp[c] = directPathSteering_[c];
  std::vector<BeamMvdrStats> beamStats(hasDirectNull ? nBeams : 0u);

  const int g = int(mvdr.guardRadius);
  const int tr = int(mvdr.trainingRadius);
  const bool validMvdrCfg = (tr > g && std::isfinite(mvdr.diagonalLoading) && mvdr.diagonalLoading >= 0.0);
  const std::size_t nPairs = (nCh * (nCh + 1u)) / 2u;
  const std::size_t nCells = std::size_t(rows) * std::size_t(columns);
  const int sideWidth = tr - g;

  // Precompute Hermitian outer products P[cell][pair] and non-subtracting 1D horizontal
  // band sums (full width 2*tr+1 for top/bottom ring bands, side width tr-g for left/right
  // bands) so every cell's hollow training ring is summed without subtracting guard cells
  // (avoiding catastrophic cancellation near strong targets/clutter) while cutting ops ~15x.
  std::vector<std::complex<double>> outerProd;
  std::vector<uint8_t> cellFinite;
  std::vector<std::complex<double>> hFull;
  std::vector<uint16_t> hFullCnt;
  std::vector<std::complex<double>> hSide;
  std::vector<uint16_t> hSideCnt;
  if (validMvdrCfg && nCells > 0 && nCh <= 8)
  {
    outerProd.assign(nCells * nPairs, {0.0, 0.0});
    cellFinite.assign(nCells, 0u);
    for (uint32_t r = 0; r < rows; ++r)
    {
      for (uint32_t c = 0; c < columns; ++c)
      {
        std::complex<double> x[8];
        bool ok = true;
        for (std::size_t ch = 0; ch < nCh; ++ch)
        {
          x[ch] = maps[ch]->data[r][c];
          if (!std::isfinite(x[ch].real()) || !std::isfinite(x[ch].imag())) { ok = false; break; }
        }
        const std::size_t cellIdx = std::size_t(r) * columns + c;
        if (!ok) continue;
        cellFinite[cellIdx] = 1u;
        auto* dst = outerProd.data() + cellIdx * nPairs;
        std::size_t p = 0;
        for (std::size_t i = 0; i < nCh; ++i)
          for (std::size_t j = 0; j <= i; ++j)
            dst[p++] = x[i] * std::conj(x[j]);
      }
    }
    hFull.assign(nCells * nPairs, {0.0, 0.0});
    hFullCnt.assign(nCells, 0u);
    hSide.assign(nCells * nPairs, {0.0, 0.0});
    hSideCnt.assign(nCells, 0u);
    for (uint32_t r = 0; r < rows; ++r)
    {
      const std::size_t rowOff = std::size_t(r) * columns;
      for (uint32_t c = 0; c < columns; ++c)
      {
        const int cLo = std::max(0, int(c) - tr);
        const int cHi = std::min(int(columns) - 1, int(c) + tr);
        auto* dstFull = hFull.data() + (rowOff + c) * nPairs;
        uint16_t cntFull = 0;
        for (int cc = cLo; cc <= cHi; ++cc)
        {
          const std::size_t srcIdx = rowOff + std::size_t(cc);
          if (!cellFinite[srcIdx]) continue;
          ++cntFull;
          const auto* src = outerProd.data() + srcIdx * nPairs;
          for (std::size_t p = 0; p < nPairs; ++p) dstFull[p] += src[p];
        }
        hFullCnt[rowOff + c] = cntFull;

        // hSide[r][c] = sum over [c .. min(cols-1, c + sideWidth - 1)]
        const int sHi = std::min(int(columns) - 1, int(c) + sideWidth - 1);
        auto* dstSide = hSide.data() + (rowOff + c) * nPairs;
        uint16_t cntSide = 0;
        for (int cc = int(c); cc <= sHi; ++cc)
        {
          const std::size_t srcIdx = rowOff + std::size_t(cc);
          if (!cellFinite[srcIdx]) continue;
          ++cntSide;
          const auto* src = outerProd.data() + srcIdx * nPairs;
          for (std::size_t p = 0; p < nPairs; ++p) dstSide[p] += src[p];
        }
        hSideCnt[rowOff + c] = cntSide;
      }
    }
  }

  for (uint32_t row = 0; row < rows; ++row)
  {
    auto* fusedRow = fused.data[row].data();
    auto* selectedRow = selectedComplex ? selectedComplex->data[row].data() : nullptr;
    uint32_t* beamRow = selectedBeams ? (selectedBeams->data() + uint64_t(row) * columns) : nullptr;
    for (uint32_t col = 0; col < columns; ++col)
    {
      std::complex<double> x[8];
      for (std::size_t c = 0; c < nCh; ++c) x[c] = maps[c]->data[row][col];

      std::complex<double> chol[8][8]{};
      bool mvdrReady = false;
      if (validMvdrCfg && !outerProd.empty())
      {
        std::complex<double> flatCov[36]{};
        uint32_t count = 0;
        const auto addVec = [&](const std::complex<double>* src, uint16_t cnt) {
          if (!cnt) return;
          count += cnt;
          for (std::size_t p = 0; p < nPairs; ++p) flatCov[p] += src[p];
        };
        // Top band: dr in [-tr .. -g-1]
        const int rTopLo = std::max(0, int(row) - tr);
        const int rTopHi = std::min(int(rows) - 1, int(row) - g - 1);
        for (int rr = rTopLo; rr <= rTopHi; ++rr)
        {
          const std::size_t idx = std::size_t(rr) * columns + col;
          addVec(hFull.data() + idx * nPairs, hFullCnt[idx]);
        }
        // Bottom band: dr in [g+1 .. tr]
        const int rBotLo = std::max(0, int(row) + g + 1);
        const int rBotHi = std::min(int(rows) - 1, int(row) + tr);
        for (int rr = rBotLo; rr <= rBotHi; ++rr)
        {
          const std::size_t idx = std::size_t(rr) * columns + col;
          addVec(hFull.data() + idx * nPairs, hFullCnt[idx]);
        }
        // Middle rows: dr in [-g .. g], left [col-tr .. col-g-1] and right [col+g+1 .. col+tr]
        const int rMidLo = std::max(0, int(row) - g);
        const int rMidHi = std::min(int(rows) - 1, int(row) + g);
        const int leftLo = int(col) - tr;
        const int leftHi = int(col) - g - 1;
        const int rightLo = int(col) + g + 1;
        for (int rr = rMidLo; rr <= rMidHi; ++rr)
        {
          const std::size_t rowOff = std::size_t(rr) * columns;
          if (leftHi >= 0)
          {
            if (leftLo >= 0)
            {
              const std::size_t idx = rowOff + std::size_t(leftLo);
              addVec(hSide.data() + idx * nPairs, hSideCnt[idx]);
            }
            else
            {
              for (int cc = 0; cc <= leftHi; ++cc)
              {
                const std::size_t idx = rowOff + std::size_t(cc);
                if (cellFinite[idx]) addVec(outerProd.data() + idx * nPairs, 1u);
              }
            }
          }
          if (rightLo < int(columns))
          {
            const std::size_t idx = rowOff + std::size_t(rightLo);
            addVec(hSide.data() + idx * nPairs, hSideCnt[idx]);
          }
        }

        if (count >= std::max<uint32_t>(uint32_t(nCh * 2u), 4u))
        {
          std::complex<double> cov[8][8]{};
          const double invCount = 1.0 / double(count);
          double trace = 0.0;
          std::size_t p = 0;
          for (std::size_t i = 0; i < nCh; ++i)
          {
            for (std::size_t j = 0; j <= i; ++j)
            {
              cov[i][j] = flatCov[p++] * invCount;
              if (i == j) { cov[i][i] = {std::max(0.0, cov[i][i].real()), 0.0}; trace += cov[i][i].real(); }
              else cov[j][i] = std::conj(cov[i][j]);
            }
          }
          if (std::isfinite(trace) && trace > 1e-18)
          {
            const double load = mvdr.diagonalLoading * (trace / double(nCh));
            for (std::size_t i = 0; i < nCh; ++i) cov[i][i] += std::complex<double>{load, 0.0};
            mvdrReady = choleskyHermitian(cov, chol, nCh);
          }
        }
      }
      else
      {
        mvdrReady = buildLoadedCovariance(maps, row, col, mvdr, chol);
      }

      std::complex<double> vDp[8]{};
      double g22 = 0.0;
      std::complex<double> nDp{0.0, 0.0};
      double refDpGainSq = 0.0;
      if (mvdrReady && hasDirectNull)
      {
        choleskySolve(chol, aDp, vDp, nCh);
        std::complex<double> g22C{0.0, 0.0};
        for (std::size_t c = 0; c < nCh; ++c)
        {
          g22C += std::conj(aDp[c]) * vDp[c];
          nDp += std::conj(vDp[c]) * x[c];
        }
        g22 = g22C.real();
        double maxBankDpSq = 0.0;
        for (uint32_t beam = 0; beam < nBeams; ++beam)
        {
          beamStats[beam] = computeBeamMvdrStats(
            chol, x, physicalSteering_[beam], aDp, vDp, true, nCh);
          if (beamStats[beam].valid)
          {
            const double dpRespSq = std::norm(beamStats[beam].g12) / beamStats[beam].g11;
            if (std::isfinite(dpRespSq) && dpRespSq > maxBankDpSq) maxBankDpSq = dpRespSq;
          }
        }
        refDpGainSq = (maxBankDpSq > 0.0 && std::isfinite(g22) && g22 > 0.0)
          ? std::min(g22, maxBankDpSq) : std::max(0.0, g22);
      }

      double bestPower = -1.0;
      uint32_t bestBeam = 0;
      std::complex<double> bestValue{};

      for (uint32_t beam = 0; beam < nBeams; ++beam)
      {
        std::complex<double> value{};
        if (mvdrReady)
        {
          const BeamMvdrStats st = hasDirectNull
            ? beamStats[beam]
            : computeBeamMvdrStats(chol, x, physicalSteering_[beam], aDp, vDp, false, nCh);
          value = evaluateLcmvBeamFromStats(st, x, physicalSteering_[beam], weights_[beam],
            aDp, g22, nDp, hasDirectNull, directGain, refDpGainSq, nCh);
        }
        else
        {
          value = evaluateWhiteNoiseBeam(x, physicalSteering_[beam], weights_[beam],
            aDp, hasDirectNull, directGain, nCh);
        }
        const double power = std::norm(value);
        if (!std::isfinite(power))
          throw std::runtime_error("MVDR coherent fusion produced non-finite beam power");
        if (power > bestPower)
        { bestPower = power; bestValue = value; bestBeam = beam + 1; }
      }

      fusedRow[col] = preservePhase ? bestValue : std::complex<double>{std::sqrt(bestPower), 0.0};
      if (selectedRow) selectedRow[col] = bestValue;
      if (beamRow) beamRow[col] = bestBeam;
    }
  }
}

std::vector<CoherentBeamBank::BearingCandidate> CoherentBeamBank::extractBearingCandidates(
  const std::vector<Map<std::complex<double>> *>& maps,
  uint32_t row, uint32_t column,
  uint32_t maxPeaks,
  const MvdrConfig* mvdr) const
{
  if (maps.empty() || maps.size() != weights_.front().size())
    throw std::invalid_argument("Coherent fusion map count does not match antenna geometry");
  if (row >= maps.front()->get_nRows() || column >= maps.front()->get_nCols())
    throw std::out_of_range("Coherent fusion cell is outside the ambiguity map");
  const std::size_t nCh = maps.size();
  const uint32_t nBeams = uint32_t(weights_.size());
  const bool hasDirectNull = directPathNullDb_ > 0.0;
  const double directGain = hasDirectNull ? std::pow(10.0, -directPathNullDb_ / 20.0) : 1.0;
  std::complex<double> x[8];
  std::complex<double> aDp[8]{};
  for (std::size_t c = 0; c < nCh; ++c)
  {
    x[c] = maps[c]->data[row][column];
    aDp[c] = directPathSteering_[c];
  }

  std::complex<double> chol[8][8]{};
  const bool mvdrReady = mvdr && buildLoadedCovariance(maps, row, column, *mvdr, chol);

  std::complex<double> vDp[8]{};
  double g22 = 0.0;
  std::complex<double> nDp{0.0, 0.0};
  double refDpGainSq = 0.0;
  std::vector<BeamMvdrStats> beamStats(mvdrReady && hasDirectNull ? nBeams : 0u);
  if (mvdrReady && hasDirectNull)
  {
    choleskySolve(chol, aDp, vDp, nCh);
    std::complex<double> g22C{0.0, 0.0};
    for (std::size_t c = 0; c < nCh; ++c)
    {
      g22C += std::conj(aDp[c]) * vDp[c];
      nDp += std::conj(vDp[c]) * x[c];
    }
    g22 = g22C.real();
    double maxBankDpSq = 0.0;
    for (uint32_t beam = 0; beam < nBeams; ++beam)
    {
      beamStats[beam] = computeBeamMvdrStats(
        chol, x, physicalSteering_[beam], aDp, vDp, true, nCh);
      if (beamStats[beam].valid)
      {
        const double dpRespSq = std::norm(beamStats[beam].g12) / beamStats[beam].g11;
        if (std::isfinite(dpRespSq) && dpRespSq > maxBankDpSq) maxBankDpSq = dpRespSq;
      }
    }
    refDpGainSq = (maxBankDpSq > 0.0 && std::isfinite(g22) && g22 > 0.0)
      ? std::min(g22, maxBankDpSq) : std::max(0.0, g22);
  }

  std::vector<double> powers(nBeams, 0.0);
  for (uint32_t beam = 0; beam < nBeams; ++beam)
  {
    std::complex<double> value{};
    if (mvdrReady)
    {
      const BeamMvdrStats st = hasDirectNull
        ? beamStats[beam]
        : computeBeamMvdrStats(chol, x, physicalSteering_[beam], aDp, vDp, false, nCh);
      value = evaluateLcmvBeamFromStats(st, x, physicalSteering_[beam], weights_[beam],
        aDp, g22, nDp, hasDirectNull, directGain, refDpGainSq, nCh);
    }
    else
    {
      value = evaluateWhiteNoiseBeam(x, physicalSteering_[beam], weights_[beam],
        aDp, hasDirectNull, directGain, nCh);
    }
    powers[beam] = std::norm(value);
  }

  std::vector<uint32_t> localMaxima;
  for (uint32_t b = 0; b < nBeams; ++b)
  {
    const uint32_t prev = (b + nBeams - 1) % nBeams;
    const uint32_t next = (b + 1) % nBeams;
    if (powers[b] >= powers[prev] && powers[b] >= powers[next] && powers[b] > 0.0)
      localMaxima.push_back(b);
  }
  if (localMaxima.empty())
  {
    const auto best = uint32_t(std::max_element(powers.begin(), powers.end()) - powers.begin());
    if (powers[best] > 0.0) localMaxima.push_back(best);
  }
  std::sort(localMaxima.begin(), localMaxima.end(),
    [&](uint32_t a, uint32_t b) { return powers[a] > powers[b]; });

  const double peakPower = localMaxima.empty() ? 0.0 : powers[localMaxima.front()];
  const double stepRad = TWO_PI / double(nBeams);
  const uint32_t limit = std::max(1u, maxPeaks);

  std::vector<BearingCandidate> result;
  result.reserve(std::min<std::size_t>(limit, localMaxima.size()));
  for (const uint32_t b : localMaxima)
  {
    if (result.size() >= limit) break;
    const double pPrev = powers[(b + nBeams - 1) % nBeams];
    const double pCurr = powers[b];
    const double pNext = powers[(b + 1) % nBeams];
    const double denom = pPrev - 2.0 * pCurr + pNext;
    double offset = 0.0;
    if (std::abs(denom) > 1e-18)
      offset = std::max(-0.5, std::min(0.5, 0.5 * (pPrev - pNext) / denom));
    double az = std::fmod((double(b) + offset) * stepRad, TWO_PI);
    if (az < 0.0) az += TWO_PI;

    BearingCandidate cand;
    cand.beamIndex = b + 1;
    cand.azimuthRad = az;
    cand.power = pCurr;
    cand.relativePowerDb = peakPower > 0.0 ? 10.0 * std::log10(pCurr / peakPower) : 0.0;
    cand.usedMvdr = mvdrReady;
    result.push_back(cand);
  }
  return result;
}

CoherentBeamBank::FrozenWindowWeights CoherentBeamBank::freezeBeamWeightsAt(
  const std::vector<Map<std::complex<double>> *>& maps,
  uint32_t row, uint32_t col,
  const MvdrConfig* mvdr) const
{
  if (maps.empty() || maps.front() == nullptr || maps.size() != weights_.front().size())
    throw std::invalid_argument("Coherent fusion map count does not match antenna geometry");
  const uint32_t rows = maps.front()->get_nRows();
  const uint32_t cols = maps.front()->get_nCols();
  if (row >= rows || col >= cols)
    throw std::out_of_range("Coherent fusion cell is outside the ambiguity map");
  for (auto* map : maps)
    if (!map || map->get_nRows() != rows || map->get_nCols() != cols)
      throw std::invalid_argument("Ambiguity-map dimensions do not match");

  const std::size_t nCh = maps.size();
  const uint32_t nBeams = uint32_t(weights_.size());
  std::complex<double> x[8]{};
  for (std::size_t c = 0; c < nCh; ++c)
  {
    x[c] = maps[c]->data[row][col];
    if (!std::isfinite(x[c].real()) || !std::isfinite(x[c].imag()))
      return FrozenWindowWeights{};
  }

  FrozenWindowWeights frozen;
  if (mvdr == nullptr)
  {
    double bestPower = -1.0;
    uint32_t bestBeam = 0;
    bool hasBest = false;
    for (uint32_t beam = 0; beam < nBeams; ++beam)
    {
      const auto& w = weights_[beam];
      double accR = 0.0;
      double accI = 0.0;
      for (std::size_t c = 0; c < nCh; ++c)
      {
        const double wr = w[c].real();
        const double wi = w[c].imag();
        accR += wr * x[c].real() - wi * x[c].imag();
        accI += wr * x[c].imag() + wi * x[c].real();
      }
      const double power = accR * accR + accI * accI;
      if (!std::isfinite(power)) return FrozenWindowWeights{};
      if (power > bestPower)
      {
        bestPower = power;
        bestBeam = beam;
        hasBest = true;
      }
    }
    if (!hasBest) return FrozenWindowWeights{};

    double wng = 0.0;
    for (std::size_t c = 0; c < nCh; ++c)
    {
      const auto wc = weights_[bestBeam][c];
      if (!std::isfinite(wc.real()) || !std::isfinite(wc.imag()))
        return FrozenWindowWeights{};
      wng += std::norm(wc);
    }
    if (!std::isfinite(wng) || !(wng > 0.0)) return FrozenWindowWeights{};

    frozen.valid = true;
    frozen.usedLcmv = false;
    frozen.beamIndex = bestBeam + 1;
    frozen.weights = weights_[bestBeam];
    frozen.whiteNoiseGain = wng;
    return frozen;
  }

  const bool hasDirectNull = directPathNullDb_ > 0.0;
  const double directGain = hasDirectNull ? std::pow(10.0, -directPathNullDb_ / 20.0) : 1.0;
  std::complex<double> aDp[8]{};
  for (std::size_t c = 0; c < nCh; ++c) aDp[c] = directPathSteering_[c];

  std::complex<double> chol[8][8]{};
  const bool mvdrReady = buildLoadedCovariance(maps, row, col, *mvdr, chol);

  std::complex<double> vDp[8]{};
  double g22 = 0.0;
  std::complex<double> nDp{0.0, 0.0};
  double refDpGainSq = 0.0;
  std::vector<BeamMvdrStats> beamStats(mvdrReady && hasDirectNull ? nBeams : 0u);
  if (mvdrReady && hasDirectNull)
  {
    choleskySolve(chol, aDp, vDp, nCh);
    std::complex<double> g22C{0.0, 0.0};
    for (std::size_t c = 0; c < nCh; ++c)
    {
      g22C += std::conj(aDp[c]) * vDp[c];
      nDp += std::conj(vDp[c]) * x[c];
    }
    g22 = g22C.real();
    double maxBankDpSq = 0.0;
    for (uint32_t beam = 0; beam < nBeams; ++beam)
    {
      beamStats[beam] = computeBeamMvdrStats(
        chol, x, physicalSteering_[beam], aDp, vDp, true, nCh);
      if (beamStats[beam].valid)
      {
        const double dpRespSq = std::norm(beamStats[beam].g12) / beamStats[beam].g11;
        if (std::isfinite(dpRespSq) && dpRespSq > maxBankDpSq) maxBankDpSq = dpRespSq;
      }
    }
    refDpGainSq = (maxBankDpSq > 0.0 && std::isfinite(g22) && g22 > 0.0)
      ? std::min(g22, maxBankDpSq) : std::max(0.0, g22);
  }

  double bestPower = -1.0;
  uint32_t bestBeam = 0;
  bool hasBest = false;
  BeamMvdrStats bestStats;
  for (uint32_t beam = 0; beam < nBeams; ++beam)
  {
    std::complex<double> value{};
    BeamMvdrStats st;
    if (mvdrReady)
    {
      st = hasDirectNull
        ? beamStats[beam]
        : computeBeamMvdrStats(chol, x, physicalSteering_[beam], aDp, vDp, false, nCh);
      value = evaluateLcmvBeamFromStats(st, x, physicalSteering_[beam], weights_[beam],
        aDp, g22, nDp, hasDirectNull, directGain, refDpGainSq, nCh);
    }
    else
    {
      value = evaluateWhiteNoiseBeam(x, physicalSteering_[beam], weights_[beam],
        aDp, hasDirectNull, directGain, nCh);
    }
    const double power = std::norm(value);
    if (!std::isfinite(power)) return FrozenWindowWeights{};
    if (power > bestPower)
    {
      bestPower = power;
      bestBeam = beam;
      bestStats = st;
      hasBest = true;
    }
  }
  if (!hasBest) return FrozenWindowWeights{};

  std::complex<double> multW[8]{};
  bool usedLcmv = false;
  if (mvdrReady)
  {
    usedLcmv = computeLcmvBeamWeightsFromStats(
      bestStats, chol, physicalSteering_[bestBeam], weights_[bestBeam],
      aDp, vDp, g22, hasDirectNull, directGain, refDpGainSq, nCh, multW);
  }
  else
  {
    computeWhiteNoiseBeamWeights(
      physicalSteering_[bestBeam], weights_[bestBeam],
      aDp, hasDirectNull, directGain, nCh, multW);
    usedLcmv = false;
  }

  double wng = 0.0;
  for (std::size_t c = 0; c < nCh; ++c)
  {
    if (!std::isfinite(multW[c].real()) || !std::isfinite(multW[c].imag()))
      return FrozenWindowWeights{};
    wng += std::norm(multW[c]);
  }
  if (!std::isfinite(wng) || !(wng > 0.0)) return FrozenWindowWeights{};

  frozen.valid = true;
  frozen.usedLcmv = usedLcmv;
  frozen.beamIndex = bestBeam + 1;
  frozen.weights.assign(multW, multW + nCh);
  frozen.whiteNoiseGain = wng;
  return frozen;
}

std::optional<std::complex<double>> CoherentBeamBank::projectCellWithFrozenWeights(
  const std::vector<Map<std::complex<double>> *>& maps,
  uint32_t row, uint32_t col,
  const FrozenWindowWeights& frozen) const
{
  const std::size_t nCh = weights_.front().size();
  if (!frozen.valid || frozen.weights.size() != nCh ||
      maps.empty() || maps.front() == nullptr || maps.size() != nCh)
    return std::nullopt;
  const uint32_t rows = maps.front()->get_nRows();
  const uint32_t cols = maps.front()->get_nCols();
  if (row >= rows || col >= cols) return std::nullopt;
  for (auto* map : maps)
    if (!map || map->get_nRows() != rows || map->get_nCols() != cols)
      return std::nullopt;

  double accR = 0.0;
  double accI = 0.0;
  for (std::size_t c = 0; c < nCh; ++c)
  {
    const auto x = maps[c]->data[row][col];
    const auto w = frozen.weights[c];
    if (!std::isfinite(x.real()) || !std::isfinite(x.imag()) ||
        !std::isfinite(w.real()) || !std::isfinite(w.imag()))
      return std::nullopt;
    accR += w.real() * x.real() - w.imag() * x.imag();
    accI += w.real() * x.imag() + w.imag() * x.real();
  }
  if (!std::isfinite(accR) || !std::isfinite(accI)) return std::nullopt;
  return std::complex<double>{accR, accI};
}

void CoherentBeamBank::projectMapWithFrozenWeights(
  const std::vector<Map<std::complex<double>> *>& maps,
  const FrozenWindowWeights& frozen,
  Map<std::complex<double>>& out) const
{
  const std::size_t nCh = weights_.front().size();
  if (!frozen.valid || frozen.weights.size() != nCh)
    throw std::invalid_argument("Frozen spatial weights are invalid or do not match antenna geometry");
  if (maps.empty() || maps.front() == nullptr || maps.size() != nCh)
    throw std::invalid_argument("Coherent fusion map count does not match antenna geometry");
  const uint32_t rows = maps.front()->get_nRows();
  const uint32_t cols = maps.front()->get_nCols();
  if (out.get_nRows() != rows || out.get_nCols() != cols)
    throw std::invalid_argument("Fused ambiguity-map dimensions do not match");
  for (auto* map : maps)
    if (!map || map->get_nRows() != rows || map->get_nCols() != cols ||
        map->delay != maps.front()->delay || map->doppler != maps.front()->doppler)
      throw std::invalid_argument("Ambiguity-map dimensions do not match");

  double wr[8], wi[8];
  for (std::size_t c = 0; c < nCh; ++c)
  {
    const auto w = frozen.weights[c];
    if (!std::isfinite(w.real()) || !std::isfinite(w.imag()))
      throw std::invalid_argument("Frozen spatial weights must be finite");
    wr[c] = w.real();
    wi[c] = w.imag();
  }

  out.delay = maps.front()->delay;
  out.doppler = maps.front()->doppler;

  const std::complex<double>* rowPtrs[8];
  for (uint32_t row = 0; row < rows; ++row)
  {
    for (std::size_t c = 0; c < nCh; ++c)
      rowPtrs[c] = maps[c]->data[row].data();
    auto* outRow = out.data[row].data();
    for (uint32_t col = 0; col < cols; ++col)
    {
      double accR = 0.0;
      double accI = 0.0;
      for (std::size_t c = 0; c < nCh; ++c)
      {
        const double xr = rowPtrs[c][col].real();
        const double xi = rowPtrs[c][col].imag();
        accR += wr[c] * xr - wi[c] * xi;
        accI += wr[c] * xi + wi[c] * xr;
      }
      if (!std::isfinite(accR) || !std::isfinite(accI))
        throw std::runtime_error("Frozen-weight projection produced non-finite value");
      outRow[col] = {accR, accI};
    }
  }
}
