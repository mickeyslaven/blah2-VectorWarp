#pragma once
#include "process/integration/GuidedPathCodec.h"
#include "process/integration/ResidentGuidedDispatch.h"
namespace blah2::integration::resident_guided::compact_paths {
struct Expansion {
  uint32_t count,rows,columns,depth,base,sourceBase;
};
struct Copy {
  uint32_t from,to,words;
};
// The enclosing Transaction owns the original bank metadata and the decoded
// descriptors until the GPU fence. H2D uploads cover one of the two device
// buffers per word. The expansion recreates the omitted path ranges in place.
struct Upload {
  std::vector<uint32_t> host;
  std::vector<Copy> direct,encoded;
  std::vector<Expansion> banks;
  uint32_t compactWords=0;
};
inline Upload prepareUpload(const Transaction& tx,const std::array<Group,3>& groups) {
  Upload upload;
  uint32_t cursor=0;
  const auto& original=tx.dispatch.metadata;
  size_t hostWords=original.size();
  bool grouped=false;
  for(const auto& bank:tx.dispatch.banks){
    const auto& group=groups[bank.slot];
    if(group.paths.empty())continue;
    const auto& request=*tx.requests[bank.slot];
    if(!valid(group,request.rows) || group.paths.size()!=request.pathValues().size())
      throw std::invalid_argument("Resident path expansion extent differs");
    const auto fullWords=group.paths.size()*coherent_gpu::shaderPathWords;
    const auto shortWords=group.rowOffsets.size()+group.paths.size()*6;
    if(fullWords>hostWords || shortWords>fullWords)
      throw std::invalid_argument("Resident compact transport exceeds the original metadata bound");
    hostWords-=fullWords-shortWords;
    grouped=true;
  }
  if(!grouped)return upload;
  upload.host.reserve(hostWords);
  const auto copyOriginal=[&](uint32_t end) {
    if(end<cursor || end>original.size())throw std::invalid_argument("Resident path copy extent differs");
    if(end>cursor) {
      upload.direct.push_back({narrow(upload.host.size()),cursor,end-cursor});
      upload.host.insert(upload.host.end(),original.begin()+cursor,original.begin()+end);
    }
    cursor=end;
  };
  for(const auto& b:tx.dispatch.banks) {
    const auto& group=groups[b.slot];
    if(group.paths.empty())continue;
    const auto& r=*tx.requests[b.slot];
    const auto base=narrow(uint64_t(b.push.pathBase)+b.push.metadataBase);
    copyOriginal(base);
    const auto end=narrow(uint64_t(base)+group.paths.size()*coherent_gpu::shaderPathWords);
    if(end>original.size())throw std::invalid_argument("Resident path expansion exceeds metadata");
    const auto source=narrow(upload.host.size());
    upload.host.insert(upload.host.end(),group.rowOffsets.begin(),group.rowOffsets.end());
    for(const auto& path:group.paths)upload.host.insert(upload.host.end(),path.begin(),path.end());
    const auto extent=narrow(upload.host.size()-source);
    upload.encoded.push_back({source,upload.compactWords,extent});
    upload.banks.push_back({narrow(group.paths.size()),r.rows,r.columns,r.depth,base,upload.compactWords});
    upload.compactWords=narrow(uint64_t(upload.compactWords)+extent);
    cursor=end;
  }
  copyOriginal(narrow(original.size()));
  if(upload.host.size()!=hostWords)throw std::invalid_argument("Resident metadata upload count differs");
  return upload;
}
} // namespace blah2::integration::resident_guided::compact_paths
