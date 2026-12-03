#pragma once
#include "process/integration/CafRingTileFixture.h"
#include "process/integration/CoherentReductionWire.h"
#include "process/integration/ResidentGuidedLayout.h"
#include "process/integration/GuidedPathCodec.h"
#include <chrono>

namespace blah2::integration::caf_ring_trial::guided_wire {
inline uint64_t stageNs() {
    static const bool enabled=[] {
        const auto* s=std::getenv("VECTORWARP_CAF_RING_GUIDED_STAGE_CLOCKS");
        return s && !std::strcmp(s,"1");
    }();
    return enabled ? uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count()) : 0;
}
using Requests=std::array<const R::Request*,3>;
namespace compact=resident_guided::compact_paths;
using Groups=std::array<compact::Group,3>;
inline constexpr uint64_t compressedBit=UINT64_C(1)<<63;
using Results=std::array<std::vector<R::Cell>,3>;
using Wire=coherent_gpu::RequestWire;
inline constexpr uint64_t maximum=UINT64_C(256)<<20;
inline constexpr uint64_t requestKind=3,replyKind=4;
struct Tile {
    uint64_t magic=UINT64_C(0x3154504f41435756),epoch=0,sequence=0,generation=0;
    uint32_t first=0,rows=0,bankMask=0,logicalPoints=0;
};
static_assert(sizeof(Tile)==48);
struct Transfer {
    uint64_t reductionMetadataUpload=0,projectionMetadataUpload=0,projectionWeightUpload=0;
    uint64_t rowUpload=0,statusReadback=0,compactReadback=0,projectedReadback=0,guidedUpload=0;
    uint64_t projectedAllocation=0,sampleAllocation=0,controlAllocation=0;
    uint64_t auditProjectedReadback=0,auditGuidedReadback=0;
    uint32_t projectedHeap=UINT32_MAX,guidedHeap=UINT32_MAX;
};
struct Descriptor {
    Tile tile;
    std::array<R::Request,3> banks{};
    Groups groups;
    Requests view() const {
        Requests result{};
        for(size_t b=0;b<3;++b)if(tile.bankMask&(1u<<b))result[b]=&banks[b];
        return result;
    }
};
struct Reply {Tile tile;Transfer transfer;};
inline bool same(const Tile& a,const Tile& b){
    return a.magic==b.magic && a.epoch==b.epoch && a.sequence==b.sequence &&
           a.generation==b.generation && a.first==b.first && a.rows==b.rows &&
           a.bankMask==b.bankMask && a.logicalPoints==b.logicalPoints;
}
inline void checkTile(const Tile& t) {
    require(t.magic==Tile{}.magic && t.epoch && t.sequence && t.generation && t.first<rows &&
            t.rows && t.rows<=128 && t.rows<=rows-t.first && t.bankMask && t.bankMask<8 &&
            t.logicalPoints && t.logicalPoints<=881132,"Invalid resident guided tile identity");
}
inline uint64_t prefixBytes(const Header& h) {
    require(h.magic==Header{}.magic && (h.version==1 || h.version==2) && h.profiles && h.profiles<=9216 &&
            h.points && h.points<=881132 && h.weights && h.weights<65536,"Invalid dynamic op4 prefix");
    return sizeof(h)+uint64_t(h.profiles)*sizeof(R::ProjectionProfile)+
           (h.version==2 ? uint64_t(h.profiles)*16+uint64_t(h.points)*4 :
                           uint64_t(h.points)*sizeof(R::ProjectionPoint))+uint64_t(h.weights)*16;
}
struct Reader {
    const uint8_t* data;
    size_t left;
    const void* take(size_t count,size_t width){
        require(width && count<=left/width,"Truncated resident guided payload");
        const auto* value=data;const size_t bytes=count*width;data+=bytes;left-=bytes;return value;
    }
    template<class T> T value(){T out;std::memcpy(&out,take(1,sizeof(T)),sizeof(T));return out;}
    template<class T> void values(std::vector<T>& v,size_t count){
        const auto* src=take(count,sizeof(T));v.resize(count);
        if(count)std::memcpy(v.data(),src,count*sizeof(T));
    }
};
inline size_t pathBytes(const R::Request& bank,const compact::Group& group) {
    if(group.paths.empty())return bank.pathValues().size()*sizeof(R::Path);
    return group.rowOffsets.size()*4+group.paths.size()*sizeof(compact::Packed);
}
template<class Append> void encode(const Tile& tile,const Requests& requests,Append append,const Groups* compactGroups=nullptr) {
    checkTile(tile);
    const auto shape=resident_guided::plan(requests);
    require(shape.columns==columns && shape.rowCount==tile.rows && shape.bankMask==tile.bankMask &&
            shape.logicalPoints==tile.logicalPoints,"Original op1 metadata differs from op4 tile");
    append(&tile,sizeof(tile));
    for(size_t b=0;b<requests.size();++b)if(const auto* r=requests[b]) {
        auto w=coherent_gpu::descriptor(*r);
        const auto* group=compactGroups ? &(*compactGroups)[b] : nullptr;
        if(group && group->paths.empty())group=nullptr;
        if(group){
            require(compact::valid(*group,r->rows) && group->paths.size()==w.paths,"Invalid compact path group");
            w.paths|=compressedBit;
        }
        require(!w.samples && !w.beams,"Resident guided payload has a host source");
        append(&w,sizeof(w));
        auto span=[&](const auto& s){if(s.size())append(s.pointer,s.size()*sizeof(s[0]));};
        if(group){
            append(group->rowOffsets.data(),group->rowOffsets.size()*sizeof(uint32_t));
            append(group->paths.data(),group->paths.size()*sizeof(compact::Packed));
        }else span(r->pathValues());
        span(r->guideValues());span(r->activeValues());
    }
}
inline Descriptor decode(const void* tail,size_t length,const Header& h) {
    require(tail && length<=maximum,"Invalid resident guided descriptor extent");
    Reader reader{static_cast<const uint8_t*>(tail),length};
    Descriptor result;result.tile=reader.value<Tile>();const auto& t=result.tile;checkTile(t);
    require(t.epoch==h.epoch && t.sequence==h.sequence && t.generation==h.history[0].generation &&
            t.logicalPoints==h.points,"Resident guided descriptor/projection identity differs");
    uint64_t expandedBytes=prefixBytes(h)+sizeof(Tile);
    for(size_t b=0;b<3;++b)if(t.bankMask&(1u<<b)){
        auto w=reader.value<Wire>();
        const bool compressed=(w.paths&compressedBit)!=0;
        w.paths&=~compressedBit;
        require(w.abi==R::version && w.rows==t.rows && w.columns==columns && w.depth==(2u<<b) &&
                !w.samples && !w.beams && !w.beamCount && w.guidedMotion==uint64_t(w.rows)*w.columns &&
                w.activeCells<=w.guidedMotion && w.paths<=R::maximumBytes/sizeof(R::Path),
                "Malformed resident guided bank fields");
        const uint64_t logicalBytes=sizeof(w)+w.paths*sizeof(R::Path)+(w.guidedMotion+w.activeCells)*4;
        require(expandedBytes<=maximum && logicalBytes<=maximum-expandedBytes,
                "Expanded resident bank exceeds original complete wire limit");
        expandedBytes+=logicalBytes;
        auto& r=result.banks[b];r.abi=w.abi;r.rows=w.rows;r.columns=w.columns;r.depth=w.depth;
        r.phaseTrials=w.trials;r.minimumCoherence=w.minimumCoherence;r.rootDepth=w.rootDepth;
        r.offsetsHz=w.offsets;r.residualPhase=w.residual;
        if(compressed) {
            auto& group=result.groups[b];
            reader.values(group.rowOffsets,size_t(w.rows)+1);
            reader.values(group.paths,w.paths);
            require(compact::valid(group,w.rows),"Invalid row offsets in compact bank");
            r.paths.resize(w.paths);
            for(uint32_t row=0;row<w.rows;++row)
                for(uint32_t i=group.rowOffsets[row];i<group.rowOffsets[row+1];++i)
                    compact::reconstruct(group.paths[i],row,w.depth,w.columns,r.paths[i]);
        }else reader.values(r.paths,w.paths);
        reader.values(r.guidedMotion,w.guidedMotion);reader.values(r.activeCells,w.activeCells);
    }
    require(!reader.left,"Trailing resident guided metadata");return result;
}
inline size_t resultBytes(const Requests& requests) {
    uint64_t n=sizeof(Reply);
    for(const auto* r:requests)if(r)n+=uint64_t(r->outputCellsCount())*sizeof(R::Cell);
    require(n<=maximum,"Resident guided return exceeds ceiling");return size_t(n);
}
} // namespace blah2::integration::caf_ring_trial::guided_wire
