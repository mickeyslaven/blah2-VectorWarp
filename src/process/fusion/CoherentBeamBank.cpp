#include "CoherentBeamBank.h"
#include "process/ambiguity/ResidentFusionWeights.h"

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
  flatWeights_.resize(std::size_t(config.beams) * config.positionsM.size());
  for (uint32_t beam = 0; beam < config.beams; ++beam)
  {
    const double azimuth = TWO_PI * double(beam) / double(config.beams);
    const double ux = std::cos(azimuth);
    const double uy = std::sin(azimuth);
    auto& weights = weights_[beam];
    weights.reserve(config.positionsM.size());
    for (std::size_t channel = 0; channel < config.positionsM.size(); ++channel)
    {
      const auto& position = config.positionsM[channel];
      for (double coordinate : position)
        if (!std::isfinite(coordinate))
          throw std::invalid_argument("Coherent fusion antenna positions must be finite");
      const double phase = waveNumber_ * (position[0] * ux + position[1] * uy);
      const auto w = normalization * std::polar(1.0, phase);
      weights.push_back(w);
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
  }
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
    const auto calibrated = blah2::resident_fusion::calibratedWeights(
      residentSteering, uint32_t(positionsM_.size()), directAnchor.data(),
      channelScale ? channelScale : unity.data(), nullFraction, channelScale != nullptr);
    for (std::size_t channel = 0; channel < positionsM_.size(); ++channel)
    {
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
