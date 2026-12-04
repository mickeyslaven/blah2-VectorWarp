#pragma once
#include "process/integration/CoherentReduction.h"
#include <array>
#include <cstring>
#include <optional>
#include <vector>

namespace blah2::integration::caf_ring_trial {
// Original 32-byte native point is {profile,column,weightBase,reserved,phase}.
// A representation is eligible only with zero reserved and one identical IEEE
// bit pair per used profile. Canonical nonfinite values retain their repair path.
struct PackedPoints {
    using R=CoherentReduction;
    using Phase=std::array<uint32_t,4>;
    static_assert(sizeof(Phase)==sizeof(std::complex<double>));
    std::vector<Phase> phases;
    std::vector<uint32_t> words;
    struct Decoded {
        const PackedPoints& data;
        struct Cursor {
            const PackedPoints& data; size_t at;
            bool operator!=(const Cursor& other) const {return at!=other.at;}
            Cursor& operator++(){++at;return *this;}
            R::ProjectionPoint operator*() const {
                const uint32_t word=data.words[at];
                R::ProjectionPoint p;
                p.profile=word&16383u;p.column=(word>>14u)&511u;p.weightBase=word>>23u;
                if (p.profile>=data.phases.size()) throw std::invalid_argument("Direct packed phase index exceeds extent");
                std::memcpy(static_cast<void*>(&p.phase), data.phases[p.profile].data(), sizeof(p.phase));
                return p;
            }
        };
        size_t size() const {return data.words.size();}
        Cursor begin() const {return {data,0};}
        Cursor end() const {return {data,size()};}
    };
    static std::optional<PackedPoints> encode(R::View<R::ProjectionPoint> input,uint32_t profiles) {
        if(!profiles || profiles>(1u<<14) || input.empty())return {};
        PackedPoints out;out.phases.resize(profiles);out.words.resize(input.size());
        std::vector<uint8_t> seen(profiles);
        for(size_t i=0;i<input.size();++i) {
            const auto& p=input[i];
            if(p.profile>=profiles || p.column>=512 || p.weightBase>=512 || p.reserved)return {};
            auto& phase=out.phases[p.profile];
            if(!seen[p.profile]) {
                std::memcpy(phase.data(),&p.phase,sizeof(phase));seen[p.profile]=1;
            } else if(std::memcmp(phase.data(),&p.phase,sizeof(phase)))return {};
            out.words[i]=p.profile|(p.column<<14u)|(p.weightBase<<23u);
        }
        return out;
    }
};
}
