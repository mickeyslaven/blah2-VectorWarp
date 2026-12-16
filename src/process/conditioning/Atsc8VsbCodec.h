#pragma once

#include <array>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace blah2::conditioning {

// ATSC 1.0 (A/53 Part 2) 8-VSB physical-layer constants.
inline constexpr double kAtscSymbolRateHz = 4.5e6 * 684.0 / 286.0;
inline constexpr double kAtscPilotOffsetHz = -kAtscSymbolRateHz / 4.0;
inline constexpr double kAtscPilotAmplitude = 1.25;
inline constexpr double kAtscRrcRolloff = 0.1152;
inline constexpr uint32_t kAtscMinimumSampleRateHz = 6000000u;

inline constexpr std::size_t kAtscSegmentSyncSymbols = 4;
inline constexpr std::size_t kAtscSegmentDataSymbols = 828;
inline constexpr std::size_t kAtscSegmentSymbols = 832;
inline constexpr std::size_t kAtscFieldDataSegments = 312;
inline constexpr std::size_t kAtscFieldTotalSegments = 313;
inline constexpr std::size_t kAtscFieldSymbols = kAtscFieldTotalSegments * kAtscSegmentSymbols; // 260,416
inline constexpr std::size_t kAtscFieldDataSymbols = kAtscFieldDataSegments * kAtscSegmentDataSymbols; // 258,336
inline constexpr std::size_t kAtscFieldSyncKnownSymbols = 704; // 4 SegSync + 511 PN511 + 3*63 PN63

inline constexpr std::size_t kAtscRsPayloadBytes = 187;
inline constexpr std::size_t kAtscRsParityBytes = 20;
inline constexpr std::size_t kAtscRsCodewordBytes = 207;
inline constexpr int kAtscRsMaxCorrectableErrors = 10;
inline constexpr std::size_t kAtscInterleaverBranches = 52;
inline constexpr std::size_t kAtscInterleaverUnitBytes = 4;
inline constexpr std::size_t kAtscFieldDataBytes = kAtscFieldDataSegments * kAtscRsCodewordBytes; // 64,584
inline constexpr std::size_t kAtscTrellisBranches = 12;

// Sync sequence generators (A/53 Part 2).
const std::array<double, kAtscSegmentSyncSymbols>& atscSegmentSyncSymbols();
const std::array<double, 511>& atscPn511Symbols();
const std::array<double, 63>& atscPn63Symbols();
std::array<double, kAtscFieldSyncKnownSymbols> atscFieldSyncKnownSymbols(bool oddField);
std::array<double, kAtscSegmentSymbols> atscFieldSyncSegmentSymbols(bool oddField);

// Exact A/53 frequency-domain Raised-Cosine / Root-Raised-Cosine masks.
// Centered at 0 Hz (RF channel center) at arbitrary sample rate fs:
void buildAtscCenteredRrcFilter(std::size_t fftSize, double sampleRateHz,
                                std::vector<double>& hRrc);
// Shifted to pilot-at-DC coordinates at rate kAtscSymbolRateHz:
// H_vsb(f) = 2 * H_rc(f - fs_sym/4), M_rc(f) = H_rc(f - fs_sym/4).
void buildAtscSymbolRateVsbFilter(std::size_t fftSize,
                                  std::vector<double>& hVsb,
                                  std::vector<double>& mRc);

// Build exact complex VSB Field Sync waveform (704 symbols, pilot-at-DC,
// optionally zero-mean without DC pilot for correlation).
std::vector<std::complex<double>> buildAtscComplexFieldSync(bool oddField,
                                                            bool includePilot);

// A/53 Part 2 Data Randomizer (G(X) = X^16+X^13+X^12+X^11+X^7+X^6+X^3+X+1, preload 0xF180).
class AtscRandomizer {
public:
  AtscRandomizer();
  void reset();
  uint8_t nextByte();
  void apply(uint8_t* bytes, std::size_t count);

private:
  uint16_t lfsr_ = 0xF180u;
};

// A/53 Part 2 Shortened Reed-Solomon RS(207,187, t=10) over GF(2^8), p(x)=0x11D, roots alpha^0..alpha^19.
class AtscReedSolomon {
public:
  AtscReedSolomon();
  void encode(const uint8_t payload[kAtscRsPayloadBytes],
              uint8_t codeword[kAtscRsCodewordBytes]) const;
  // Returns number of corrected byte errors (0..10), or -1 if uncorrectable.
  int decode(uint8_t codeword[kAtscRsCodewordBytes]) const;
  bool verify(const uint8_t codeword[kAtscRsCodewordBytes]) const;

private:
  using Syndromes = std::array<uint8_t, kAtscRsParityBytes>;
  Syndromes syndromes(const uint8_t* codeword) const;
  uint8_t gfMul(uint8_t a, uint8_t b) const;
  uint8_t gfDiv(uint8_t a, uint8_t b) const;
  uint8_t gfInv(uint8_t a) const;

  std::array<uint8_t, 512> exp_{};
  std::array<uint8_t, 256> log_{};
  std::array<uint8_t, kAtscRsParityBytes + 1> gen_{}; // gen_[0] = coeff of x^20 = 1
  std::array<std::array<uint8_t, 256>, kAtscRsParityBytes> mulAlpha_{}; // multiplication by successive powers of alpha
};

// A/53 Part 2 52-branch convolutional byte interleaver (B=52, M=4).
class AtscByteInterleaver {
public:
  AtscByteInterleaver();
  void reset();
  uint8_t interleaveByte(uint8_t input);
  uint8_t deinterleaveByte(uint8_t input);

private:
  struct Branch {
    std::vector<uint8_t> ring;
    std::size_t head = 0;
  };
  std::array<Branch, kAtscInterleaverBranches> txBranches_;
  std::array<Branch, kAtscInterleaverBranches> rxBranches_;
  std::size_t txCommutator_ = 0;
  std::size_t rxCommutator_ = 0;
};

// A/53 Part 2 12-way interleaved rate-2/3 trellis encoder + soft-decision 4-state Viterbi decoder.
struct AtscFecStats {
  uint32_t totalRsSegments = 0;
  uint32_t correctedRsSegments = 0;
  uint32_t uncorrectedRsSegments = 0;
  uint32_t correctedRsBytes = 0;
  std::size_t viterbiChangedSymbols = 0;
  std::size_t rsChangedSymbols = 0;
};

class AtscTrellisCodec {
public:
  AtscTrellisCodec();
  void reset();

  // Encode 64,584 interleaved bytes for one complete Data Field (312 data segments)
  // into 258,336 8-VSB data symbols (excluding Segment Sync & Field Sync).
  void encodeFieldData(const uint8_t* interleavedBytes,
                       std::vector<double>& outDataSymbols);

  // Soft-decision 12-way 4-state Viterbi decoder over arbitrary contiguous stream
  // of equalized 8-VSB data symbols (already stripped of Segment Sync & Field Sync).
  // startSegmentInField selects the A/53 (seg % 3)*4 encoder alignment of symbol 0.
  static void viterbiDecodeDataStream(const double* softDataSymbols,
                                      std::size_t count,
                                      uint32_t startSegmentInField,
                                      std::vector<double>& outHardSymbols,
                                      std::vector<uint8_t>* outDecodedZ3 = nullptr);

  // Full ATSC FEC decode + RS(207,187) correction + clean trellis re-encoding
  // over a symbol stream containing full/partial Data Fields with known Field Sync
  // positions `fieldSyncStarts` and parities `fieldSyncOdd`.
  // `softSymbols` has pilot already removed (centered on {-7..+7}).
  static AtscFecStats decodeAndReencodeSymbols(
      const std::vector<double>& softSymbols,
      const std::vector<std::size_t>& fieldSyncStarts,
      const std::vector<bool>& fieldSyncOdd,
      bool enableRsFec,
      std::vector<double>& outCleanSymbols);

  // Access single-branch state transition tables (A/53 Fig 5.5).
  static uint8_t nextConvState(uint8_t state, uint8_t x1);
  static uint8_t outZ10(uint8_t state, uint8_t x1);

private:
  std::array<uint8_t, kAtscTrellisBranches> precoderState_{};
  std::array<uint8_t, kAtscTrellisBranches> convState_{};
};

// Standards-compliant ATSC 1.0 8-VSB baseband generator & modulator.
struct AtscModulationParams {
  double sampleRateHz = 6144000.0;
  double startSymbolOffset = 0.0; // Symbol index corresponding to output sample k = 0.
  double symbolRateHz = kAtscSymbolRateHz;
  double cfoHz = 0.0;
  std::complex<double> complexGain{1.0, 0.0};
  bool includePilot = true;
};

// Generate standards-compliant ATSC 1.0 8-VSB symbol stream (randomizer -> RS(207,187)
// -> 52-branch byte interleaver -> 12-way trellis -> Segment Sync + Field Sync).
std::vector<double> generateAtsc8VsbFields(uint32_t numFields,
                                           uint64_t seed,
                                           bool startOddField = false);

// Build the symbol-rate complex baseband ATSC 8-VSB waveform `uTx` (step 1 of modulation).
void buildAtscSymbolRateTxWaveform(const std::vector<double>& symbolsWithoutPilot,
                                   bool includePilot,
                                   std::vector<std::complex<double>>& uTx);

// Resample symbol-rate `uTx` to `params.sampleRateHz` and apply gain/CFO rotation (steps 2-3).
void resampleAndModulateAtscTxWaveform(const std::vector<std::complex<double>>& uTx,
                                       std::size_t outputSamples,
                                       const AtscModulationParams& params,
                                       std::vector<std::complex<double>>& output);

// Modulate real 8-VSB symbols `a_n in {-7..+7}` (without pilot) into RF-channel-centered
// complex baseband IQ at `params.sampleRateHz` (>= 6.0 MHz).
void modulateAtscSymbolsToBaseband(const std::vector<double>& symbolsWithoutPilot,
                                   std::size_t outputSamples,
                                   const AtscModulationParams& params,
                                   std::vector<std::complex<double>>& output);

// Analytical remodulated pilot tone in RF-channel-centered complex baseband at `params.sampleRateHz`,
// matching the exact pilot contribution produced by `modulateAtscSymbolsToBaseband`.
void subtractAtscAnalyticalPilot(const std::vector<std::complex<double>>& inputWithPilot,
                                 const AtscModulationParams& params,
                                 std::vector<std::complex<double>>& outputWithoutPilot);

// Fast Kaiser-windowed sinc fractional resampler (20-tap, 256-phase LUT, <-72 dB distortion
// and 0.00 dB passband droop for signals bandlimited below 0.30 * inputRate).
class KaiserSincResampler {
public:
  static constexpr int kTaps = 20;
  static constexpr int kHalfTaps = kTaps / 2;
  static constexpr int kPhases = 256;

  explicit KaiserSincResampler(double cutoffRatio = 0.39, double beta = 8.0);

  // Evaluate input at continuous index `pos` (in input samples).
  std::complex<double> sampleAt(const std::complex<double>* input,
                                std::size_t inputSize,
                                double pos) const;

  void resampleLinearGrid(const std::complex<double>* input,
                          std::size_t inputSize,
                          double startPos,
                          double stepPerOutput,
                          std::size_t outputSize,
                          std::vector<std::complex<double>>& output) const;

private:
  std::array<std::array<double, kTaps>, kPhases + 1> table_{};
};

} // namespace blah2::conditioning
