#pragma once
#include "process/integration/CafRingPackedPoints.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <vector>

namespace blah2::integration::caf_ring_trial::direct_points {
using R = CoherentReduction;
class Refused : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};
inline void require(bool condition, const char* message) {
    if (!condition) throw Refused(message);
}

struct Motion {
    uint32_t profile = 0;
    uint32_t usedAges = 0;
    std::array<int32_t,8> shifts{};
    std::array<PackedPoints::Phase,8> phases{};
};
struct Group {
    uint32_t cell;
    uint16_t motion;
    uint16_t beam;
};
static_assert(sizeof(Group)==8);
struct Row {
    uint32_t profileCount=0, firstProfile=0;
    std::vector<Motion> motions;
    std::array<std::vector<Group>,3> groups;
    std::array<uint32_t,3> firstPoint{};
    template<class Prepared>
    void select(uint32_t cell, unsigned bank, uint32_t beam, uint32_t key,
                uint32_t delayWidth, uint32_t deepest, const Prepared& selected) {
        require(bank<3,"Direct packed bank exceeds extent");
        const unsigned depth = 2u << bank;
        require(key < motions.size() && key <= UINT16_MAX && beam && beam <= UINT16_MAX &&
                depth <= deepest && deepest <= 8 && selected.ages >= depth && delayWidth,
                "Direct packed row selection exceeds bounds");
        auto& t = motions[key];
        t.profile = (key / delayWidth) * deepest;
        // Selection's key names one immutable prepared motion for this row.
        // A shorter bank may be the first actual use of this key.
        for (unsigned a=t.usedAges; a<depth; ++a) {
            t.shifts[a] = selected.sample[a].shift;
            std::memcpy(t.phases[a].data(), &selected.phase[a], sizeof(PackedPoints::Phase));
        }
        t.usedAges = std::max(t.usedAges, depth);
        groups[bank].push_back({cell,static_cast<uint16_t>(key),static_cast<uint16_t>(beam)});
    }
};

// The caller joins row selection before construction and joins every row
// writer before taking the immutable view or sending the descriptor.
struct Tile {
    std::vector<Row>& rows;
    uint32_t first,end,columns,perRow,beams,channels;
    PackedPoints packed;
    Tile(std::vector<Row>& selected, uint32_t begin, uint32_t finish,
         uint32_t width, uint32_t profileCount, uint32_t beamCount, uint32_t channelCount)
        :rows(selected),first(begin),end(finish),columns(width),perRow(profileCount),
         beams(beamCount),channels(channelCount) {
        require(begin<finish && finish<=rows.size() && finish-begin<=128 && width && width<=512 &&
                profileCount && uint64_t(finish-begin)*profileCount <= (1u<<14) &&
                channelCount && channelCount<=8 && beamCount && beamCount<=512,
                "Direct packed tile geometry exceeds bounds");
        uint64_t n=0, profiles=0;
        for (unsigned row=first; row<end; ++row) {
            auto& selected=rows[row];
            require(selected.profileCount<=perRow,"Direct packed row profile extent exceeds maximum");
            selected.firstProfile=static_cast<uint32_t>(profiles);
            profiles+=selected.profileCount;
            for (unsigned b=0; b<3; ++b) {
                rows[row].firstPoint[b]=static_cast<uint32_t>(n);
                const auto count=rows[row].groups[b].size();
                require(count <= width, "Direct packed row has too many cells");
                n+=count*(2u<<b);
            }
        }
        require(n<=881132, "Direct packed tile exceeds qualified point capacity");
        packed.phases.resize(profiles);
        packed.words.resize(n);
    }
    void writeRow(uint32_t row) {
        require(row>=first && row<end, "Direct packed row is outside tile");
        const auto& selected=rows[row];
        const uint32_t base=selected.firstProfile;
        std::vector<uint8_t> seen(selected.profileCount);
        for (const auto& m:selected.motions) {
            for (unsigned a=0; a<m.usedAges; ++a) {
                const auto p=m.profile+a;
                require(p<selected.profileCount,"Direct packed row profile outside its table");
                auto& stored=packed.phases[base+p];
                if (seen[p]) require(stored==m.phases[a],"Direct packed phases differ at a shared profile");
                else {stored=m.phases[a];seen[p]=1;}
            }
        }
        for (unsigned b=0;b<3;++b) {
            const unsigned depth=2u<<b;
            size_t out=selected.firstPoint[b];
            for (const auto& g:selected.groups[b]) {
                require(g.cell/columns==row && g.motion<selected.motions.size() &&
                        g.beam && g.beam<=beams,"Direct packed cell geometry differs");
                const auto& motion=selected.motions[g.motion];
                require(depth<=motion.usedAges, "Direct packed cell exceeds selected motion");
                const uint32_t column=g.cell%columns;
                for (unsigned age=0;age<depth;++age) {
                    const int64_t shifted=int64_t(column)+motion.shifts[age];
                    const uint32_t weight=(age*beams+g.beam-1u)*channels;
                    require(shifted>=0 && shifted<512 && weight<512, "Direct packed field exceeds word");
                    packed.words[out++]=(base+motion.profile+age)|(uint32_t(shifted)<<14u)|(weight<<23u);
                }
            }
        }
    }
    size_t size() const {return packed.words.size();}
    // ParentTile checks this independently against canonical active support.
    // Contiguous age order and the sample stride imply all age destinations
    // from the terminal cell; no native per-age destination vector is needed.
    template<class Layout,class Requests>
    void verify(const Layout& layout,const Requests& requests) const {
        require(layout.logicalPoints==size() && layout.columns==columns &&
                layout.rowCount==end-first,"Direct packed destination count differs");
        for (const auto& descriptor:layout.rows) {
            const auto& bank=layout.banks[descriptor.bank];
            const auto& request=*requests[descriptor.bank];
            const auto active=request.activeValues();
            const unsigned row=(descriptor.sampleFirst-bank.sampleBase)/(bank.depth*columns);
            require(row<end-first,"Direct packed destination row exceeds tile");
            const auto& selected=rows[first+row];
            const auto& groups=selected.groups[descriptor.bank];
            require(selected.firstPoint[descriptor.bank]==descriptor.firstPoint &&
                    groups.size()==descriptor.count,"Direct packed row ordinal differs");
            for (unsigned j=0;j<descriptor.count;++j) {
                const unsigned k=descriptor.activeFirst+j;
                const uint32_t cell=bank.dense?k:active[k];
                require(groups[j].cell==first*columns+cell,
                        "Direct packed terminal differs from original guided support");
            }
        }
    }
};
}
