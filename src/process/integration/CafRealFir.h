#pragma once
#include "process/integration/CoherentReduction.h"
#include <cmath>
#include <stdexcept>
#include <string>

namespace blah2::integration::caf_ring_trial::real_fir {
template<class Profiles>
bool supports(const Profiles& profiles) {
    bool usesFir=false;
    for (const auto& profile:profiles) {
        if (!profile.taps) continue;
        if (profile.taps!=16) return false;
        usesFir=true;
        for (const auto coefficient:profile.coefficients)
            if (!std::isfinite(coefficient.real()) || coefficient.imag()!=0.0) return false;
    }
    return usesFir;
}

// Installing this variant requires supports() to inspect the actual immutable
// profile set bound in the same transaction. Raw nonfinite or zero products
// retain both original signed-zero products and original NaN propagation.
inline std::string specialize(std::string source) {
    const std::string original="precise dvec2 term=multiplyOrdered(z,complexNumber(profile+8u+tap*4u));";
    const auto at=source.find(original);
    if (at==std::string::npos || source.find(original,at+original.size())!=std::string::npos)
        throw std::logic_error("Original FIR multiplication site changed");
    return source.replace(at,original.size(),R"glsl(
      uint coefficientAt=profile+8u+tap*4u;
      precise dvec2 term=z*number(coefficientAt);
      if (!finiteComplex(z) || any(equal(term,dvec2(0.0))))
        term=multiplyOrdered(z,complexNumber(coefficientAt));
)glsl");
}
}
