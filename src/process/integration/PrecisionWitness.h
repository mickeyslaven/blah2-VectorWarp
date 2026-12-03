#pragma once
#include "process/integration/CoherentReduction.h"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#if defined(__linux__)
#include <unistd.h>
#endif
namespace blah2::integration::caf_ring_trial::precision {
inline void sampleWords(uint64_t seq,uint32_t first,uint32_t points,const void* data,bool packedSamples=false){
    const char* setting=std::getenv("VECTORWARP_CAF_RING_PRECISION_WITNESS");
    if(!setting || std::strcmp(setting,"1") || !points)return;
    const unsigned n=std::min(129u,points);
    const auto* src=static_cast<const unsigned char*>(data);
    for(unsigned batch=0;batch<n;batch+=8){
        char line[768];
        int at=std::snprintf(line,sizeof(line),"caf_precision_words seq=%llu first=%u points=%u batch=%u values=",
                             (unsigned long long)seq,first,points,batch);
        for(unsigned i=batch;i<std::min(batch+8,n);++i){
            const uint64_t pos=n==1?0:uint64_t(points-1)*i/(n-1);
            uint32_t w[6];std::memcpy(w,src+(packedSamples?i:pos)*sizeof(CoherentReduction::ProjectionCell),sizeof(w));
            at+=std::snprintf(line+at,sizeof(line)-at,"%s%08x%08x%08x%08x%08x%08x",i==batch?"":",",
                             w[1],w[0],w[3],w[2],w[4],w[5]);
        }
        line[at++]='\n';
#if defined(__linux__)
        ssize_t written;
        do {written=::write(STDERR_FILENO,line,static_cast<size_t>(at));} while(written<0 && errno==EINTR);
        if(written!=at)throw std::runtime_error("Projection numeric witness write incomplete");
#else
        if(std::fwrite(line,1,static_cast<size_t>(at),stderr)!=static_cast<size_t>(at))
            throw std::runtime_error("Projection numeric witness write incomplete");
#endif
    }
}
}
