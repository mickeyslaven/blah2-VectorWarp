#pragma once
// Fixed-hypothesis publication on the resident postprocess queue. The ordinary
// detector owns per-bank interpolation and key selection. This stage combines
// those immutable winners with matched-family results before the final centroid.
namespace gpu_candidate_merge {
inline constexpr uint32_t familyWords=14, accountingFirst=60, accountingBankWords=16,
 accountingWords=49, controlWords=accountingFirst+accountingWords;
// Per depth 2/4/8: selected families, frozen phases, tested phases, threshold
// accepts, interpolated accepts, accepted families, no accepted family,
// ordinary overlap, key exclusion, centroid exclusion, published families,
// unevaluated phases, interpolation exclusions, three reserved zeros.
// Word48 counts published ordinary detections. Invalid transactions never
// publish a receipt. Counters are GPU-produced, independent of host logging.
enum Fate : uint32_t { noCandidate, admitted, powerOverlap, keyCompetition, centroidCompetition, published };
const std::string declarations=std::string("#version 450\n")+float_float::glsl+R"glsl(
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Postprocess {uint m[];};
layout(binding=1) readonly buffer Ordinary {uint s[];};
layout(binding=2) buffer Workspace {uint w[];};
layout(binding=3) buffer Control {uint ctrl[];};
layout(binding=4) buffer Canonical {uint outWords[];};
layout(binding=5) readonly buffer Families {uint f[];};
layout(binding=6) readonly buffer Phases {uint ph[];};
layout(binding=7) readonly buffer MatchedIdentity {uint stamp[];};
layout(binding=8) readonly buffer MatchedCount {uint batchState[];};
layout(push_constant) uniform P {uint count;uint op;uint first;uint phases;int unused;} p;
uint indexOf(){return gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;}
vec2 readD(uint at){return ff_from_f64_bits(uvec2(m[at],m[at+1u]));}
vec2 dopplerAt(uint row){return readD(m[44]+2u*row);}
vec2 delayAt(uint column){return ff_from_i32(int(m[m[45]+column]));}
)glsl";
constexpr const char* body=R"glsl(
const uint missing=0xffffffffu;
uint familyAt(uint i){return ctrl[38]+14u*i;}
uint ordinaryFlags(uint key){return s[m[39]+key];}
bool powerAt(uint key){return (ordinaryFlags(key)&248u)!=0u;}
uint winnerAt(uint key){return w[key];}
bool occupied(uint key){return powerAt(key)||winnerAt(key)!=0u;}
vec2 phaseD(uint at){return ff_from_f64_bits(uvec2(ph[at],ph[at+1u]));}
vec2 familyD(uint at){return ff_from_f64_bits(uvec2(w[at],w[at+1u]));}
uint valueWord(uint key,uint k){
 return powerAt(key)?s[m[42]+6u*key+k]:w[familyAt(winnerAt(key)-1u)+k];}
vec2 valueD(uint key,uint k){return ff_from_f64_bits(uvec2(valueWord(key,k),valueWord(key,k+1u)));}
vec4 point(uint key){return vec4(valueD(key,0u),valueD(key,2u));}
void fail(uint code){atomicCompSwap(ctrl[0],0u,code);}
bool finiteD(vec2 v){return ff_finite(v);}

void reduceFamily(uint i){
 uint target=familyAt(p.first+i);
 w[target+9u]=missing;w[target+12u]=0u;w[target+13u]=missing;
 for(uint k=0u;k<14u;++k)if(stamp[k]!=ctrl[44u+k]){fail(407u);return;}
 if(stamp[14]!=uint(p.unused)||stamp[15]!=0u){fail(407u);return;}
 uint families=batchState[0],phases=batchState[2];
 if(batchState[1]!=0u||batchState[3]!=0u||families>p.count||phases>p.phases||
    phases<families||phases>16u*families){fail(408u);return;}
 if(i>=families)return;
 uint fAt=32u*i,depth=f[fAt],n=f[fAt+1u],first=f[fAt+9u];
 uint cell=f[fAt+24u],bank=f[fAt+27u],lineage=f[fAt+28u];
 if(cell>=m[34]||bank>=3u||depth!=(2u<<bank)||depth>outWords[12]||
    (n!=1u&&n!=2u*depth)||first>phases||n>phases-first||
    (lineage&65535u)!=((depth<<8u)|(5u+bank))){fail(401u);return;}
 if((i==0u&&first!=0u)||(i!=0u&&first!=f[fAt-32u+9u]+f[fAt-32u+1u])||
    (i+1u==families&&first+n!=phases)){fail(410u);return;}
 if((atomicOr(w[ctrl[35]+cell],1u<<bank)&(1u<<bank))!=0u){fail(402u);return;}
 uint stats=60u+16u*bank;atomicAdd(ctrl[stats],1u);atomicAdd(ctrl[stats+1u],n);
 uint best=missing;vec2 ratio=vec2(-1.0,0.0);
 for(uint j=0u;j<n;++j){
  uint at=40u*(first+j);
  if(ph[at+31u]!=0u||ph[at+39u]!=0u||ph[at+29u]>1u||
     ph[at+30u]>ph[at+29u]||ph[at+38u]>ph[at+30u]){fail(403u);return;}
  atomicAdd(ctrl[stats+2u],ph[at+29u]);atomicAdd(ctrl[stats+3u],ph[at+30u]);
  atomicAdd(ctrl[stats+4u],ph[at+38u]);atomicAdd(ctrl[stats+11u],1u-ph[at+29u]);
  atomicAdd(ctrl[stats+12u],ph[at+30u]-ph[at+38u]);
  if(ph[at+38u]==0u)continue;
  vec2 v=phaseD(at+26u);
  if(!finiteD(v)||ff_lt(v,vec2(1.0,0.0))||!finiteD(phaseD(at+32u))||
     !finiteD(phaseD(at+34u))||!finiteD(phaseD(at+36u))){fail(403u);return;}
  if(ff_gt(v,ratio)){best=j;ratio=v;}
 }
 w[target+6u]=cell;w[target+7u]=f[fAt+29u];w[target+8u]=lineage;
 if(best==missing){atomicAdd(ctrl[stats+6u],1u);return;}
 atomicAdd(ctrl[stats+5u],1u);
 uint phase=40u*(first+best),hyp=f[fAt+25u]+best;
 uint hi=f[fAt+26u]+uint(hyp<f[fAt+25u]);if(hi<f[fAt+26u]){fail(401u);return;}
 for(uint j=0u;j<6u;++j)w[target+j]=ph[phase+32u+j];
 uint key=candidateKeyAtBits(uvec2(ph[phase+32u],ph[phase+33u]),phaseD(phase+34u));
 if(key==missing){fail(404u);return;}
 w[target+9u]=key;w[target+10u]=hyp;w[target+11u]=hi;w[target+12u]=1u;
}
void reduceCompactFamily(uint i){
 uint target=familyAt(p.first+i);
 w[target+9u]=missing;w[target+12u]=0u;w[target+13u]=missing;
 for(uint k=0u;k<14u;++k)if(stamp[k]!=ctrl[44u+k]){fail(407u);return;}
 if(stamp[14]!=uint(p.unused)||stamp[15]!=0u){fail(407u);return;}
 uint families=batchState[0],phases=batchState[2];
 if(batchState[1]!=0u||batchState[3]!=0u||families>p.count||phases>p.phases||
    phases<families||phases>16u*families){fail(408u);return;}
 if(i>=families)return;
 uint fAt=32u*i,depth=f[fAt],n=f[fAt+1u],first=f[fAt+9u];
 uint cell=f[fAt+24u],bank=f[fAt+27u],lineage=f[fAt+28u];
 if(cell>=m[34]||bank>=3u||depth!=(2u<<bank)||depth>outWords[12]||
    (n!=1u&&n!=2u*depth)||first>phases||n>phases-first||
    (lineage&65535u)!=((depth<<8u)|(5u+bank))){fail(401u);return;}
 if((i==0u&&first!=0u)||(i!=0u&&first!=f[fAt-32u+9u]+f[fAt-32u+1u])||
    (i+1u==families&&first+n!=phases)){fail(410u);return;}
 if((atomicOr(w[ctrl[35]+cell],1u<<bank)&(1u<<bank))!=0u){fail(402u);return;}
 uint cAt=16u*i;
 uint ev=ph[cAt],acc=ph[cAt+1u],ret=ph[cAt+2u],best=ph[cAt+3u];
 uint err=ph[cAt+4u],res=ph[cAt+5u];
 if(err!=0u||res!=0u||ev>n||acc>ev||ret>acc||(ret==0u?best!=missing:best>=n)){fail(403u);return;}
 uint stats=60u+16u*bank;
 atomicAdd(ctrl[stats],1u);atomicAdd(ctrl[stats+1u],n);
 atomicAdd(ctrl[stats+2u],ev);atomicAdd(ctrl[stats+3u],acc);
 atomicAdd(ctrl[stats+4u],ret);atomicAdd(ctrl[stats+11u],n-ev);
 atomicAdd(ctrl[stats+12u],acc-ret);
 w[target+6u]=cell;w[target+7u]=f[fAt+29u];w[target+8u]=lineage;
 if(best==missing){atomicAdd(ctrl[stats+6u],1u);return;}
 vec2 v=phaseD(cAt+6u);
 if(!finiteD(v)||ff_lt(v,vec2(1.0,0.0))||!finiteD(phaseD(cAt+8u))||
    !finiteD(phaseD(cAt+10u))||!finiteD(phaseD(cAt+12u))){fail(403u);return;}
 atomicAdd(ctrl[stats+5u],1u);
 uint hyp=f[fAt+25u]+best;
 uint hi=f[fAt+26u]+uint(hyp<f[fAt+25u]);if(hi<f[fAt+26u]){fail(401u);return;}
 for(uint j=0u;j<6u;++j)w[target+j]=ph[cAt+8u+j];
 uint key=candidateKeyAtBits(uvec2(ph[cAt+8u],ph[cAt+9u]),phaseD(cAt+10u));
 if(key==missing){fail(404u);return;}
 w[target+9u]=key;w[target+10u]=hyp;w[target+11u]=hi;w[target+12u]=1u;
}

void chooseKey(uint i){
 uint at=familyAt(i),key=w[at+9u];if(key==missing)return;
 vec4 center=vec4(familyD(at),familyD(at+2u)),radius=vec4(readD(68u),readD(70u));
 uvec4 bounds=candidateBounds(center,radius);
 if(powerAt(key)){w[at+12u]=2u;return;}
 for(uint r=bounds.x;r<bounds.y;++r)for(uint c=bounds.z;c<bounds.w;++c){
  uint other=r*m[33]+c;
  if(powerAt(other)&&insideCentroid(point(other),center,radius)){w[at+12u]=2u;return;}
 }
 vec2 snr=familyD(at+4u);uint prior=atomicAdd(w[key],0u);
 for(;;){
  if(prior!=0u){
   uint other=familyAt(prior-1u),bank=w[at+8u]&255u,otherBank=w[other+8u]&255u;
   bool earlier=bank<otherBank||(bank==otherBank&&w[at+6u]<w[other+6u]);
   if(!temporalCandidateBetter(false,snr,false,familyD(other+4u),readD(96u),earlier))return;
  }
  uint observed=atomicCompSwap(w[key],prior,i+1u);if(observed==prior)return;prior=observed;
 }
}
void finalCentroid(uint key){
 uint stronger=missing;
 if(powerAt(key)){
  uint flags=ordinaryFlags(key),code=flags>>26u,mask=flags&248u;
  int column=int(key%m[33])+int((code-1u)%3u)-1,row=int(key/m[33])+int((code-1u)/3u)-1;
  if(code<1u||code>9u||bitCount(mask)!=1||row<0||row>=int(m[32])||column<0||column>=int(m[33]))
   fail(406u);
 }
 if(occupied(key)){
  vec4 center=point(key),radius=vec4(readD(68u),readD(70u));uvec4 bounds=candidateBounds(center,radius);
  vec2 snr=valueD(key,4u);bool current=(ordinaryFlags(key)&128u)!=0u;
  for(uint r=bounds.x;r<bounds.y&&stronger==missing;++r)for(uint c=bounds.z;c<bounds.w;++c){
   uint other=r*m[33]+c;
   if(other!=key&&occupied(other)&&insideCentroid(center,point(other),radius)&&
      temporalCandidateBetter((ordinaryFlags(other)&128u)!=0u,valueD(other,4u),current,snr,readD(96u),false)){
    stronger=other;break;
   }
  }
 }
 w[ctrl[36]+key]=stronger;
 w[ctrl[40]+key]=uint(occupied(key)&&stronger==missing);
}
void finishFate(uint i){
 uint at=familyAt(i),key=w[at+9u],fate=w[at+12u];if(fate==0u)return;
 uint stats=60u+16u*((w[at+8u]&255u)-5u);
 if(fate==2u){atomicAdd(ctrl[stats+7u],1u);return;}
 if(fate!=1u){fail(409u);return;}
 if(winnerAt(key)!=i+1u){w[at+12u]=3u;atomicAdd(ctrl[stats+8u],1u);return;}
 uint stronger=w[ctrl[36]+key];
 w[at+12u]=stronger==missing?5u:4u;w[at+13u]=stronger;
 atomicAdd(ctrl[stats+(stronger==missing?10u:9u)],1u);
}
void emit(uint i){
 if(i==0u){outWords[1]=ctrl[0]!=0u?ctrl[0]:(ctrl[11]>outWords[3]?405u:0u);
  outWords[2]=outWords[1]!=0u?0u:ctrl[11];}
 if(ctrl[0]!=0u||ctrl[11]>outWords[3]||i>=ctrl[11])return;
 uint key=w[ctrl[41]+i],at=32u+32u*i;
 for(uint j=0u;j<6u;++j)outWords[at+j]=valueWord(key,j);
 for(uint j=9u;j<32u;++j)outWords[at+j]=0u;
 if(powerAt(key)){
  atomicAdd(ctrl[108u],1u);
  uint flags=ordinaryFlags(key),code=flags>>26u;
  int column=int(key%m[33])+int((code-1u)%3u)-1,row=int(key/m[33])+int((code-1u)/3u)-1;
  uint bank=(flags&128u)!=0u?0u:uint(findLSB(flags&120u))-2u;
  uint depth=bank==0u?1u:(bank<=2u?2u:(bank==3u?4u:8u));
  int dx=int((flags>>17u)&7u)-2,dy=int((flags>>20u)&63u)-16;
  outWords[at+6u]=uint(row)*m[33]+uint(column);
  outWords[at+7u]=(flags>>8u)&511u;
  outWords[at+8u]=bank|(depth<<8u)|((uint(dx)&255u)<<16u)|((uint(dy)&255u)<<24u);
 }else{
  uint family=familyAt(winnerAt(key)-1u);
  for(uint j=6u;j<=8u;++j)outWords[at+j]=w[family+j];
 }
}
void main(){
 uint i=indexOf();if(i>=p.count)return;
 if(p.op==5u){emit(i);return;}
 if(p.op==0u){if(i==0u&&(m[0]!=0u||m[78]==0u||m[34]!=ctrl[34]||
    min(m[74],m[79])!=outWords[12]))fail(400u);return;}
 if(p.op==1u)reduceFamily(i);
 else if(p.op==6u)reduceCompactFamily(i);
 else if(p.op==2u)chooseKey(i);
 else if(p.op==3u)finalCentroid(i);
 else if(p.op==4u)finishFate(i);
}
)glsl";
inline std::string shaderSource(){
 return std::string(declarations)+track_before_detect::pathRankingShaderSource+
  gpu_postprocess::gridKeyAndNeighborhood+body;
}
// The canonical stable compactor takes its offsets from metadata, so the merge
// can supply private keep/indices/tile space without overwriting ordinary data.
constexpr const char* compactDeclarations=R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) buffer Metadata {uint m[];};
layout(binding=2) buffer Scratch {uint s[];};
layout(push_constant) uniform P {uint count;uint a;uint b;uint c;int d;} p;
uint indexOf(){return gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;}
)glsl";
class Stage {
 Context& context_;
 Buffer &ordinary_,&post_;
 const uint32_t cells_,detectionCapacity_,familyCapacity_,tiles_;
 uint32_t familyCount_=0,batchCount_=0;
 bool open_=false;
 std::shared_ptr<Buffer> work_,output_;
 std::unique_ptr<Buffer> control_;
 std::unique_ptr<Kernel> merge_,reduce_,count_,prefix_,scatter_;
 uint64_t boundFamiliesId_=0,boundPhasesId_=0,boundStampId_=0,boundStatusId_=0;
 std::vector<Buffer*> bindings(Buffer& families,Buffer& phases,Buffer& stamp,Buffer& status)const{
  return {&post_,&ordinary_,work_.get(),control_.get(),output_.get(),&families,&phases,&stamp,&status};
 }
 void requireLocal(const Buffer& b,uint64_t size)const{
  if(&b.context!=&context_||!b.handle||!(b.properties&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)||
      size>b.bytes||b.bytes>context_.candidate.properties.limits.maxStorageBufferRange)
   throw std::invalid_argument("Candidate merge requires same-device resident buffer of admitted extent");
 }
public:
 static std::vector<PrecompileSpec> precompileSpecs(){
  std::vector<PrecompileSpec> out;
  out.push_back(PrecompileSpec{shaderSource(),9u,sizeof(Push)});
  for(const char* body:{gpu_postprocess::compactBody,gpu_postprocess::compactPrefixBody,gpu_postprocess::compactScatterBody})
   out.push_back(PrecompileSpec{std::string(compactDeclarations)+body,3u,sizeof(Push)});
  return out;
 }
 Stage(Context& context,gpu_postprocess::Stage& source,uint32_t detectionCapacity,uint32_t familyCapacity,
       std::shared_ptr<Buffer> sharedWork={},std::shared_ptr<Buffer> sharedOutput={})
  :Stage(context,source.ordinaryWinners(),detectionCapacity,familyCapacity,std::move(sharedWork),std::move(sharedOutput)){}
 Stage(Context& context,gpu_postprocess::OrdinaryWinners source,uint32_t detectionCapacity,uint32_t familyCapacity,
       std::shared_ptr<Buffer> sharedWork={},std::shared_ptr<Buffer> sharedOutput={})
  :context_(context),ordinary_(source.scratch),post_(source.metadata),
   cells_(source.layout.cells),detectionCapacity_(detectionCapacity),familyCapacity_(familyCapacity),
   tiles_((cells_+127u)/128u){
  namespace format=canonical_gpu_detections;
  static_assert(format::schema==1&&format::headerWords==32&&format::recordWords==32&&format::primary==8);
  const auto& limits=context.candidate.properties.limits;
  const uint64_t words=5ull*cells_+tiles_+uint64_t(familyWords)*familyCapacity_;
  if(&post_.context!=&context||!detectionCapacity_||familyCapacity_>3u*4096u||
     words>UINT32_MAX||words*4>limits.maxStorageBufferRange||
     format::bytes(detectionCapacity_)>limits.maxStorageBufferRange||
     limits.maxPerStageDescriptorStorageBuffers<9||limits.maxDescriptorSetStorageBuffers<9)
   throw std::invalid_argument("Candidate merge capacity or storage descriptors unsupported");
  requireLocal(ordinary_,source.layout.bytes);
  const auto device=VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  work_=(sharedWork&&sharedWork->bytes==words*4)?std::move(sharedWork):std::make_shared<Buffer>(context,words*4,device);
  control_=std::make_unique<Buffer>(context,controlWords*4,device);
  output_=(sharedOutput&&sharedOutput->bytes==format::bytes(detectionCapacity_))?std::move(sharedOutput):std::make_shared<Buffer>(context,format::bytes(detectionCapacity_),device);
  const auto sourceText=shaderSource();
  merge_=std::make_unique<Kernel>(context,sourceText.c_str(),bindings(*work_,*work_,*work_,*work_));
  reduce_=std::make_unique<Kernel>(context,sourceText.c_str(),bindings(*work_,*work_,*work_,*work_));
  const auto compact=[&](const char* text){
   const auto glsl=std::string(compactDeclarations)+text;
   return std::make_unique<Kernel>(context,glsl.c_str(),std::vector<Buffer*>{control_.get(),work_.get(),work_.get()});
  };
  count_=compact(gpu_postprocess::compactBody);
  prefix_=compact(gpu_postprocess::compactPrefixBody);
  scatter_=compact(gpu_postprocess::compactScatterBody);
 }
 // Start or restart at a completed ordinary frame on the same queue. Host
 // supplies only exact acquisition identity/control; the command owns a copy.
 void begin(VkCommandBuffer cb,const integration::matched_cfar::FrameStamp& frame,uint64_t generation,uint64_t consumed,
     const std::array<uint64_t,8>& newestFirst,uint32_t available){
  namespace format=canonical_gpu_detections;
  static_assert(sizeof(frame)==64&&offsetof(integration::matched_cfar::FrameStamp,batch)==56);
  const uint64_t newest=frame.sequence;
  if(!cb||!frame.valid()||frame.batch!=0||
      !available||available>8||newest<available)
   throw std::invalid_argument("Candidate merge endpoint support invalid");
  for(uint32_t i=0;i<8;++i)if(newestFirst[i]!=(i<available?newest-i:0))
   throw std::invalid_argument("Candidate merge endpoint sequences differ");
  std::array<uint32_t,format::headerWords> header{};
  header[format::version]=format::schema;header[format::capacity]=detectionCapacity_;
  header[format::available]=available;
  const auto pair=[&](uint32_t at,uint64_t value){header[at]=uint32_t(value);header[at+1]=uint32_t(value>>32);};
  pair(format::epoch,frame.epoch);pair(format::newest,newest);pair(format::generation,generation);pair(format::consumed,consumed);
  for(uint32_t i=0;i<available;++i)pair(format::sequences+2*i,newestFirst[i]);
  std::array<uint32_t,controlWords> ctrl{};
  std::memcpy(ctrl.data()+44,&frame,sizeof(frame));
  ctrl[34]=cells_;ctrl[40]=cells_;ctrl[41]=2*cells_;ctrl[43]=3*cells_;
  ctrl[35]=3*cells_+tiles_;ctrl[36]=ctrl[35]+cells_;ctrl[38]=ctrl[36]+cells_;
  barrier(cb);
  vkCmdUpdateBuffer(cb,output_->handle,0,sizeof(header),header.data());
  vkCmdUpdateBuffer(cb,control_->handle,0,sizeof(ctrl),ctrl.data());
  vkCmdFillBuffer(cb,work_->handle,0,uint64_t(cells_)*4,0);
  if(familyCapacity_){
   vkCmdFillBuffer(cb,work_->handle,uint64_t(ctrl[35])*4,uint64_t(cells_)*4,0);
  }
  barrier(cb);
  merge_->append(cb,{1,0,0,0,0});computeBarrier(cb);
  familyCount_=0;batchCount_=0;open_=true;
 }
 // The matched producer owns batch descriptors through completion. A new
 // allocation may be rebound only after the previous submission is fenced.
 void appendBatch(VkCommandBuffer cb,Buffer& descriptors,Buffer& phases,Buffer& stamp,Buffer& status,uint32_t count,uint32_t phaseCount){
  const bool compact=(phaseCount&integration::matched_cfar::compactSummaryFlag)!=0u;
  const uint32_t actualPhases=phaseCount&~integration::matched_cfar::compactSummaryFlag;
  if(!cb||!open_||!count||count>integration::matched_cfar::residentMaximumFamilies||count>familyCapacity_-familyCount_||actualPhases<count||actualPhases>16u*count)
   throw std::invalid_argument("Candidate merge family batch extent invalid");
  requireLocal(descriptors,uint64_t(count)*128);
  requireLocal(phases,compact?uint64_t(count)*sizeof(integration::matched_cfar::CompactFamily):uint64_t(actualPhases)*160);
  requireLocal(stamp,64);requireLocal(status,16);
  if(descriptors.id!=boundFamiliesId_||phases.id!=boundPhasesId_||stamp.id!=boundStampId_||status.id!=boundStatusId_){
   reduce_->bindBuffers(bindings(descriptors,phases,stamp,status));
   boundFamiliesId_=descriptors.id;boundPhasesId_=phases.id;boundStampId_=stamp.id;boundStatusId_=status.id;
  }
  computeBarrier(cb);
  reduce_->append(cb,{count,compact?6u:1u,familyCount_,actualPhases,int32_t(++batchCount_)});
  computeBarrier(cb);familyCount_+=count;
 }
 void appendCompactBatch(VkCommandBuffer cb,Buffer& descriptors,Buffer& compactSummaries,Buffer& stamp,Buffer& status,uint32_t count,uint32_t phaseCount){
  appendBatch(cb,descriptors,compactSummaries,stamp,status,count,phaseCount|integration::matched_cfar::compactSummaryFlag);
 }
 void finish(VkCommandBuffer cb){
  if(!cb||!open_)throw std::logic_error("Candidate merge frame missing");
  if(familyCount_){merge_->append(cb,{familyCount_,2,0,0,0});computeBarrier(cb);}
  merge_->append(cb,{cells_,3,0,0,0});computeBarrier(cb);
  if(familyCount_){merge_->append(cb,{familyCount_,4,0,0,0});computeBarrier(cb);}
  gpu_postprocess::appendStableCompaction(cb,*count_,*prefix_,*scatter_,cells_,0);
  merge_->append(cb,{std::min(cells_,detectionCapacity_),5,0,0,0});computeBarrier(cb);
  open_=false;
 }
 Buffer& outputBuffer()const{return *output_;}
 Buffer& accountingBuffer()const{return *control_;}
 static constexpr uint64_t accountingByteOffset=uint64_t(accountingFirst)*4;
 static constexpr uint64_t accountingBytes=uint64_t(accountingWords)*4;
 // Qualification can inspect family fate/suppressor by submission order and
 // each grid key's first stronger neighbour after the frame fence.
 Buffer& decisionBuffer()const{return *work_;}
 uint32_t familyDecisionWord(uint32_t i)const{
  if(i>=familyCount_)throw std::out_of_range("Candidate merge family decision");
  return 5u*cells_+tiles_+familyWords*i;
 }
 uint32_t firstSuppressorWord(uint32_t key)const{
  if(key>=cells_)throw std::out_of_range("Candidate merge grid decision");
  return 4u*cells_+tiles_+key;
 }
};
} // namespace gpu_candidate_merge
