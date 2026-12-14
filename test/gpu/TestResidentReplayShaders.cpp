// Linux/macOS CPU-only compiler check. Never creates a Vulkan instance/device.
#include "../../core/VulkanBackend.private.cpp"
#include "../../core/GpuWidebandStage.private.h"
#include "process/integration/CoherentReductionShader.h"
#include "../../core/ResidentBeamCalibrationShader.h"
namespace blah2 {
#include "../../core/ResidentNativeGuidedShader.h"
}
namespace {
std::vector<uint32_t> compile(const std::string& name,const std::string& source){
 glslang_input_t input{};input.language=GLSLANG_SOURCE_GLSL;input.stage=GLSLANG_STAGE_COMPUTE;
 input.client=GLSLANG_CLIENT_VULKAN;input.client_version=GLSLANG_TARGET_VULKAN_1_0;
 input.target_language=GLSLANG_TARGET_SPV;input.target_language_version=GLSLANG_TARGET_SPV_1_0;
 input.code=source.c_str();input.default_version=450;input.default_profile=GLSLANG_NO_PROFILE;
 input.messages=static_cast<glslang_messages_t>(GLSLANG_MSG_SPV_RULES_BIT|GLSLANG_MSG_VULKAN_RULES_BIT);
 input.resource=glslang_default_resource();
 std::unique_ptr<glslang_shader_t,decltype(&glslang_shader_delete)> shader(glslang_shader_create(&input),glslang_shader_delete);
 if(!shader||!glslang_shader_preprocess(shader.get(),&input)||!glslang_shader_parse(shader.get(),&input))
  throw std::runtime_error(name+": "+(shader?glslang_shader_get_info_log(shader.get()):"allocation failed"));
 std::unique_ptr<glslang_program_t,decltype(&glslang_program_delete)> program(glslang_program_create(),glslang_program_delete);
 if(!program)throw std::runtime_error("Program allocation failed");
 glslang_program_add_shader(program.get(),shader.get());
 if(!glslang_program_link(program.get(),input.messages))throw std::runtime_error(name+": "+glslang_program_get_info_log(program.get()));
 glslang_program_SPIRV_generate(program.get(),input.stage);
 const size_t words=glslang_program_SPIRV_get_size(program.get());
 if(!words)throw std::runtime_error("SPIR-V generation failed");
 const uint32_t* ptr=glslang_program_SPIRV_get_ptr(program.get());
 return std::vector<uint32_t>(ptr,ptr+words);
}
void compileBothFmaModes(const std::string& name,const std::string& source,unsigned& count,unsigned& fmaDistinct,bool expectDiff=true){
 const auto dekker=compile(name+"[dekker]",float_float::withFma(source,false));
 ++count;
 if(!float_float::usesFloatFloat(source.c_str()))return;
 const auto fmaSrc=float_float::withFma(source,true);
 if(float_float::withFma(fmaSrc,true)!=fmaSrc)
  throw std::runtime_error(name+": withFma is not idempotent");
 if(fmaSrc==source)
  throw std::runtime_error(name+": withFma did not inject FF_USE_FMA");
 const auto fma=compile(name+"[fma]",fmaSrc);
 ++count;
 if(fma!=dekker)++fmaDistinct;
 else if(expectDiff)
  throw std::runtime_error(name+": FMA and Dekker SPIR-V modules did not differ");
 const auto exactSrc=float_float::withFma(source,true,true);
 if(float_float::withFma(exactSrc,true,true)!=exactSrc)
  throw std::runtime_error(name+": withFma(exact) is not idempotent");
 (void)compile(name+"[fma-exact]",exactSrc);
 ++count;
}
}
int main(){try{
 static_assert(uint32_t(blah2::ReferenceMode::capturedArray)==1);
 static_assert(uint32_t(blah2::ReferenceMode::capturedDedicated)==2);
 // Retired supplied-reference and unknown modes fail before any device exists.
 for(uint32_t mode:{0u,3u,UINT32_MAX}){
  blah2::ResidentFrameConfig config;
  config.reference.mode=static_cast<blah2::ReferenceMode>(mode);
  try{blah2::gpu_resident::validate(config);throw std::runtime_error("Invalid reference mode accepted");}
  catch(const std::invalid_argument& error){
   if(std::string(error.what())!="GPU_RESIDENT_UNSUPPORTED reference mode")throw;
  }
 }
 if(!glslang_initialize_process())throw std::runtime_error("Shader compiler unavailable");
 // The exact one-bin display contract uses three bounded parallel passes.
 blah2::ReferenceSpectrumConfig spectrum; spectrum.referenceChannels={0,1}; spectrum.bandwidthHz=2400000;
 const auto shape=blah2::gpu_reference::validate(spectrum,1200000,2,2400000);
 const auto reduction=blah2::gpu_reference::spectrumReductionLayout(shape.decimation,uint64_t(shape.chunks)*16);
 if(!shape.folded||shape.bins!=1||shape.transform!=1||shape.decimation!=1200000||
    reduction.partials!=9375||reduction.passes!=3||reduction.values!=9449)
  throw std::runtime_error("Full-bandwidth spectrum geometry/performance bound changed");
 for(uint32_t n:{1u,8u,127u,128u,129u,16383u,16384u,16385u,1200000u,2097152u}){
  const auto layout=blah2::gpu_reference::spectrumReductionLayout(n,uint64_t(1+(n-1)/32)*16);
  uint32_t terms=n,source=0,destination=layout.firstOffset;
  for(uint32_t pass=0;pass<layout.passes;++pass){
   const uint32_t outputs=1+(terms-1)/128;
   if(destination+outputs>layout.values||
      (pass&&!(destination+outputs<=source||source+terms<=destination)))
    throw std::runtime_error("Spectrum reduction aliases unread terms or exceeds scratch");
   if(pass+1==layout.passes&&(outputs!=1||destination!=0))
    throw std::runtime_error("Spectrum reduction final bin geometry differs");
   source=destination;destination=destination==0?layout.split:0;terms=outputs;
  }
  try{blah2::gpu_reference::spectrumReductionLayout(n,uint64_t(layout.values)*16-1);
   throw std::runtime_error("Insufficient spectrum scratch accepted");}catch(const std::invalid_argument&){}
 }
 for(uint32_t invalid:{0u,UINT32_MAX}){
  try{blah2::gpu_reference::spectrumReductionLayout(invalid,UINT64_MAX);
   throw std::runtime_error("Invalid spectrum reduction geometry accepted");}catch(const std::invalid_argument&){}
 }
 // Existing narrow-band and non-divisor frequency selection is unchanged.
 spectrum.bandwidthHz=2000;
 const auto narrow=blah2::gpu_reference::validate(spectrum,1200000,2,2400000);
 const auto uneven=blah2::gpu_reference::validate(spectrum,65535,2,2400000);
 if(!narrow.folded||narrow.bins!=1200||narrow.decimation!=1000||uneven.folded||uneven.transform!=65535)
  throw std::runtime_error("Spectrum frequency/bin semantics changed");
 unsigned count=0,fmaDistinct=0;
 // Verify fail-safe opt-out env parsing (never forces FMA on; only disables).
 if(float_float::fmaDisabledByEnv(nullptr,nullptr)||
    float_float::fmaDisabledByEnv("0",nullptr)||
    float_float::fmaDisabledByEnv("",nullptr)||
    float_float::fmaDisabledByEnv(nullptr,"1")||
    !float_float::fmaDisabledByEnv("1",nullptr)||
    !float_float::fmaDisabledByEnv("true",nullptr)||
    !float_float::fmaDisabledByEnv(nullptr,"0")||
    !float_float::fmaDisabledByEnv("1","1"))
  throw std::runtime_error("fmaDisabledByEnv policy contract violated");
 if(std::string(float_float::pipelineCacheSuffix(false))==std::string(float_float::pipelineCacheSuffix(true))||
    std::string(float_float::pipelineCacheSuffix(false,false))==std::string(float_float::pipelineCacheSuffix(false,true))||
    std::string(float_float::pipelineCacheSuffix(true,true))!=std::string(float_float::pipelineCacheSuffix(true,false)))
  throw std::runtime_error("pipelineCacheSuffix must distinguish Dekker, noexact, and auto FMA");
 {
  const char* prevCache=std::getenv("VECTORWARP_VULKAN_CACHE_DIR");
  const std::string savedCache=prevCache?prevCache:"";
  setenv("VECTORWARP_VULKAN_CACHE_DIR","/tmp/vw-fma-cache-check",1);
  VkPhysicalDeviceProperties props{};props.vendorID=0x106bu;props.deviceID=1u;props.driverVersion=1u;
  const auto pAuto=blah2::pipelineCachePath(props,false,false);
  const auto pNoExact=blah2::pipelineCachePath(props,false,true);
  const auto pDekker=blah2::pipelineCachePath(props,true,false);
  if(prevCache)setenv("VECTORWARP_VULKAN_CACHE_DIR",savedCache.c_str(),1);
  else unsetenv("VECTORWARP_VULKAN_CACHE_DIR");
  if(pAuto.empty()||pNoExact.empty()||pDekker.empty()||pAuto==pDekker||pAuto==pNoExact||pNoExact==pDekker)
   throw std::runtime_error("pipelineCachePath must distinguish auto FMA, noexact, and Dekker fallback");
 }
 if(float_float::glslFor(true)==float_float::glslFor(false))
  throw std::runtime_error("glslFor(true) and glslFor(false) must differ");
 if(float_float::withFma(blah2::multiplySource,true)!=blah2::multiplySource)
  throw std::runtime_error("withFma modified pure FP32 shader");
 {
  const auto minimal=[](bool useFma,bool exactOps=false){
   return std::string("#version 450\nlayout(local_size_x=1) in;\n")+float_float::glslFor(useFma,exactOps)+
    "layout(binding=0) buffer B{vec2 v[];};void main(){v[0]=ff_two_prod(v[0].x,v[0].y);}\n";
  };
  const auto spv0=compile("glslFor[dekker]",minimal(false));
  const auto spv1=compile("glslFor[fma]",minimal(true,false));
  const auto spv2=compile("glslFor[fma-exact]",minimal(true,true));
  if(spv0==spv1)throw std::runtime_error("glslFor(true) and glslFor(false) produced identical SPIR-V");
  if(!float_float::decorateFmaNoContraction(spv0.data(),spv0.size()).empty())
   throw std::runtime_error("decorateFmaNoContraction modified Dekker SPIR-V");
  const auto spv1Patched=float_float::decorateFmaNoContraction(spv1.data(),spv1.size());
  if(spv1Patched.size()<=spv1.size())
   throw std::runtime_error("decorateFmaNoContraction did not decorate GLSL.std.450 Fma");
  if(!float_float::decorateFmaNoContraction(spv1Patched.data(),spv1Patched.size()).empty())
   throw std::runtime_error("decorateFmaNoContraction is not idempotent");
  if(!float_float::decorateFmaNoContraction(spv2.data(),spv2.size()).empty())
   throw std::runtime_error("decorateFmaNoContraction must leave exact-ops SPIR-V untouched");
  count+=3;
 }
 for(const auto& shader:std::array<std::pair<const char*,const char*>,5>{{
  {"surveillance-cast",blah2::gpu_resident::surveillanceSource},
  {"surveillance-subtract",blah2::gpu_resident::subtractSource},
  {"surveillance-pack",blah2::gpu_resident::surveillancePackSource},
  {"surveillance-subtract-pack",blah2::gpu_resident::subtractPackSource},
  {"presentation-downsample",blah2::gpu_resident::presentationDownsampleSource}}}){
  compileBothFmaModes(shader.first,shader.second,count,fmaDistinct,false);
 }
 for(const auto& shader:blah2::gpu_reference::shaderSources()){
  compileBothFmaModes("reference-"+shader.first,shader.second,count,fmaDistinct,false);
 }
 for(const auto& shader:blah2::gpu_tracker::shaderSources()){
  compileBothFmaModes("tracker-"+shader.first,shader.second,count,fmaDistinct,false);
 }
 for(bool replay:{false,true}){
  for(const auto& shader:blah2::gpu_postprocess::shaderSources(replay)){
   if(shader.second.find("for(;;)")!=std::string::npos)
    throw std::runtime_error("Unbounded for(;;) loop in postprocess shader "+shader.first);
   if(shader.first=="temporal_merge"&&(shader.second.find("for(uint iter=0u;iter<64u;++iter)")==std::string::npos||
      shader.second.find("reject(212u);")==std::string::npos))
    throw std::runtime_error("temporal_merge CAS loop missing bounded 64-iteration cap or reject(212u)");
   compileBothFmaModes(shader.first,shader.second,count,fmaDistinct,false);}
  for(const auto& shader:blah2::gpu_postprocess::shaderSources(replay,64))if(shader.first=="tbd"){
   compileBothFmaModes("tbd-64",shader.second,count,fmaDistinct,false);}
  for(bool coherent:{false,true})for(bool selected:{false,true}){
   if(selected&&!coherent){
    try{blah2::gpu_resident::fusionShader(coherent,replay,selected);
     throw std::runtime_error("Noncoherent selected phasor accepted");}
    catch(const std::invalid_argument&){}continue;
   }
   const auto source=blah2::gpu_resident::fusionShader(coherent,replay,selected);
   if(!replay&&!selected&&source!=(coherent?blah2::gpu_resident::coherentFusionSourceStr:blah2::gpu_resident::fusionSourceStr))
    throw std::runtime_error("Default-off fusion source changed");
   compileBothFmaModes("fusion",source,count,fmaDistinct,true);
   compileBothFmaModes("fusion-tiled",blah2::gpu_resident::fusionTiledShader(coherent,replay,selected),count,fmaDistinct,true);}
 }
 for(bool coherent:{false,true}){
  compileBothFmaModes("fusion-levels-tiled",blah2::gpu_resident::fusionLevelsTiledShader(coherent),count,fmaDistinct,false);
 }
 // Verify all remaining resident/integration/ATSC/beam/guided/merge float-float shaders
 // compile cleanly under both Dekker and FF_USE_FMA and emit distinct SPIR-V.
 compileBothFmaModes("candidate-merge",blah2::gpu_candidate_merge::shaderSource(),count,fmaDistinct,false);
 compileBothFmaModes("atsc-pilot",blah2::gpu_reference::atscPilotShader,count,fmaDistinct,true);
 for(const auto& s:std::array<std::pair<const char*,const std::string*>,16>{{
  {"atsc-unpack",&blah2::gpu_atsc_remod::kUnpackPilotShader},
  {"atsc-fft1",&blah2::gpu_atsc_remod::kFftFourStep1Shader},
  {"atsc-fft2",&blah2::gpu_atsc_remod::kFftFourStep2Shader},
  {"atsc-rrc",&blah2::gpu_atsc_remod::kRrcUpsampleShader},
  {"atsc-kaiser",&blah2::gpu_atsc_remod::kKaiserResampleShader},
  {"atsc-pn511",&blah2::gpu_atsc_remod::kPn511CorrShader},
  {"atsc-ibdfe",&blah2::gpu_atsc_remod::kIbdfeShader},
  {"atsc-dacir",&blah2::gpu_atsc_remod::kDaCirAndUtxShader},
  {"atsc-viterbi",&blah2::gpu_atsc_remod::kTiledViterbiShader},
  {"atsc-viterbi-lds",&blah2::gpu_atsc_remod::kTiledViterbiLdsShader},
  {"atsc-viterbi-cert",&blah2::gpu_atsc_remod::kTiledViterbiCertShader},
  {"atsc-viterbi-fallback",&blah2::gpu_atsc_remod::kTiledViterbiFallbackShader},
  {"atsc-viterbi-fallback-lds",&blah2::gpu_atsc_remod::kTiledViterbiFallbackLdsShader},
  {"atsc-sync",&blah2::gpu_atsc_remod::kSyncInsertMerShader},
  {"atsc-align",&blah2::gpu_atsc_remod::kRemodAlignFinalizeShader},
  {"atsc-whiten",&blah2::gpu_atsc_remod::kAmbiguityWhitenShader}}}){
  compileBothFmaModes(s.first,*s.second,count,fmaDistinct,false);
 }
 if(blah2::gpu_atsc_remod::kTiledViterbiShader.find("shTb[24][64]")==std::string::npos ||
    blah2::gpu_atsc_remod::kTiledViterbiLdsShader.find("shTb[20][64]")==std::string::npos ||
    blah2::gpu_atsc_remod::kTiledViterbiFallbackShader.find("shTb[24][64]")==std::string::npos ||
    blah2::gpu_atsc_remod::kTiledViterbiFallbackLdsShader.find("shTb[20][64]")==std::string::npos ||
    blah2::gpu_atsc_remod::kTiledViterbiCertShader.find("0.9990234375")==std::string::npos)
  throw std::runtime_error("ATSC Viterbi LDS/Cert variant dimension or guard mismatch");
 for(bool packed : {false,true}) {
  using Stage=blah2::gpu_sparse_eca_cd::Stage;
  compileBothFmaModes("sparse-batch-bc",Stage::fftPackAccumShaderSource(packed,true),count,fmaDistinct,true);
  compileBothFmaModes("sparse-early-select",Stage::fftPackAccumShaderSource(packed,false,true,false),count,fmaDistinct,true);
  compileBothFmaModes("sparse-early-select-batch-bc",Stage::fftPackAccumShaderSource(packed,true,true,false),count,fmaDistinct,true);
  compileBothFmaModes("sparse-early-select-verify",Stage::fftPackAccumShaderSource(packed,true,true,true),count,fmaDistinct,true);
 }
 compileBothFmaModes("sparse-eca-packed-fft",blah2::gpu_sparse_eca_cd::Stage::fftPackAccumShaderSource(true),count,fmaDistinct,true);
 compileBothFmaModes("sparse-eca-packed-apply",blah2::gpu_sparse_eca_cd::Stage::applyGuardShaderSource(true),count,fmaDistinct,false);
 {
  for(uint32_t size:{1u,2u,3u,32u,401u,601u,8192u,65535u})
   for(uint32_t row=0;row<size;++row){
    const uint32_t x=row+size/2+1u;
    if((x>=size?x-size:x)!=x%size)throw std::runtime_error("Doppler wrap mismatch");
   }
  // Includes the final padded FFT chunk, halos, asymmetric lags and one-sample tails.
  for(uint32_t pad:{0u,9u,400u})for(uint32_t samples:{65537u,236832u,236833u,3072000u}){
   const uint32_t nfft=8192,hop=nfft-pad-391u,blocks=(samples+hop-1)/hop;
   std::vector<uint8_t> owners(samples,0);
   for(uint32_t b0=0;b0<blocks;b0+=32){
    const uint32_t nb=std::min(32u,blocks-b0);
    for(uint32_t b=0;b<nb;++b)for(uint32_t m=0;m<nfft;++m){
     const int ri=int((b0+b)*hop)-int(pad)+int(m);
     if(m>=pad&&m-pad<hop&&uint32_t(ri)<samples){
      if(ri<0||++owners[uint32_t(ri)]!=1)throw std::runtime_error("Duplicate packed reference owner");
     }
    }
    for(uint32_t j=b0*hop;j<std::min(samples,(b0+nb)*hop);++j)
     if(owners[j]!=1)throw std::runtime_error("Packed reference read before write");
   }
  }
 }
 compileBothFmaModes("sparse-eca-cd-fft",blah2::gpu_sparse_eca_cd::Stage::fftPackAccumShaderSource(),count,fmaDistinct,true);
 // Verify exact overlap-save extract + fused ePost workgroup bijection and bounds
 // across full, partial-last-group, sub-block, and 5-lane 3,072,000-sample sizes.
 {
  constexpr uint32_t kStep=7168u,kWgsPerBlock=kStep/128u,kChunk=64u;
  for(uint32_t nSamples:{1u,127u,128u,129u,7167u,7168u,7169u,64u*7168u-1u,64u*7168u+1u,3072000u}){
   const uint32_t maxRmsWgs=(nSamples+127u)/128u;
   const uint32_t numOsBlocks=(nSamples+kStep-1u)/kStep;
   std::vector<uint8_t> wgHits(maxRmsWgs,0u);
   uint64_t validSamples=0u;
   for(uint32_t b0=0u;b0<numOsBlocks;b0+=kChunk){
    const uint32_t nb=std::min(kChunk,numOsBlocks-b0);
    if(b0*kWgsPerBlock>=maxRmsWgs)throw std::runtime_error("Whitening chunk base exceeded maxRmsWgs");
    const uint32_t chunkWgs=std::min(nb*kWgsPerBlock,maxRmsWgs-b0*kWgsPerBlock);
    for(uint32_t wg=0u;wg<chunkWgs;++wg){
     const uint32_t globalWg=b0*kWgsPerBlock+wg;
     if(wg>=nb*kWgsPerBlock||globalWg>=maxRmsWgs)throw std::runtime_error("Whitening fused extract out-of-bounds globalWg");
     if(wgHits[globalWg]!=0u)throw std::runtime_error("Whitening fused extract duplicate partial write");
     wgHits[globalWg]=1u;
     const uint32_t b=wg/kWgsPerBlock;
     for(uint32_t lid=0u;lid<128u;++lid){
      const uint32_t j=(wg-b*kWgsPerBlock)*128u+lid;
      const uint32_t outIdx=globalWg*128u+lid;
      const uint32_t refOutIdx=(b0+b)*kStep+j;
      if(outIdx!=refOutIdx)throw std::runtime_error("Whitening fused extract index mismatch");
      if(outIdx<nSamples)++validSamples;
     }
    }
   }
   if(validSamples!=nSamples)throw std::runtime_error("Whitening fused extract valid sample coverage mismatch");
   for(uint8_t hit:wgHits)if(hit!=1u)throw std::runtime_error("Whitening fused extract missed a partial workgroup");
  }
  const auto& sparseSrc=blah2::gpu_sparse_eca_cd::Stage::fftPackAccumShaderSource();
  if(sparseSrc.find("vec2 a = fftA[idx];")==std::string::npos||
     sparseSrc.find("if (p.useFftGram != 0u)")==std::string::npos)
   throw std::runtime_error("SparseEcaCd mode 2 single-loop shared fftA load seam missing");
  for(const auto& tiled:{blah2::gpu_resident::fusionTiledSourceStr,blah2::gpu_resident::coherentFusionTiledSourceStr}){
   if(tiled.find("if(c+1u<p.channels){memoryBarrierShared();barrier();}")==std::string::npos)
    throw std::runtime_error("Tiled fusion uniform final-channel barrier guard missing");
  }
 }
 compileBothFmaModes("matched-cfar",blah2::integration::matched_cfar::shader,count,fmaDistinct,true);
 compileBothFmaModes("matched-cfar-fused",blah2::integration::matched_cfar::fusedCompactShader,count,fmaDistinct,false);
 compileBothFmaModes("matched-rank",blah2::integration::matched_cfar::rankShaderStr,count,fmaDistinct,true);
 compileBothFmaModes("matched-rank-2048",blah2::integration::matched_cfar::rank2048ShaderStr,count,fmaDistinct,true);
 compileBothFmaModes("matched-rank-radix",blah2::integration::matched_cfar::rankRadixShaderStr,count,fmaDistinct,false);
 compileBothFmaModes("matched-rank-sort4096",blah2::integration::matched_cfar::rankRadixSort4096ShaderStr,count,fmaDistinct,false);
 compileBothFmaModes("matched-descriptor",blah2::integration::matched_cfar::descriptorShaderStr,count,fmaDistinct,false);
 compileBothFmaModes("coherent-projection",blah2::integration::coherent_gpu::projectionShaderStr,count,fmaDistinct,true);
 compileBothFmaModes("coherent-direct-fir",blah2::integration::coherent_gpu::directFirShaderStr,count,fmaDistinct,true);
 compileBothFmaModes("coherent-reduction",blah2::integration::coherent_gpu::reductionShaderStr,count,fmaDistinct,true);
 compileBothFmaModes("coherent-fused-reduction",blah2::integration::coherent_gpu::fusedReductionShaderStr,count,fmaDistinct,false);
 compileBothFmaModes("beam-calibration",resident_beam_calibration::shaderStr,count,fmaDistinct,true);
 compileBothFmaModes("native-guided",blah2::resident_native_guided::shader(),count,fmaDistinct,true);
 {
  const auto refFft0=blah2::gpu_native::withGeometry(blah2::gpu_native::autoFftPass1,1024,256,false);
  const auto refFft1=blah2::gpu_native::withGeometry(blah2::gpu_native::autoFftPass1,1024,256,true);
  if(compile("native-fft[dekker]",refFft0)==compile("native-fft[fma]",refFft1))
   throw std::runtime_error("Native refinement FMA and Dekker SPIR-V modules did not differ");
  count+=2;++fmaDistinct;
 }
 // Compile every FIR input specialization and transform geometry with
 // both verified FMA and the portable split-product implementation.
 for(uint32_t n : {1024u,2048u,4096u}){
  using namespace blah2::gpu_native;
  for(const auto& source : {firPass1(FirInput::reference),firPass1(FirInput::weighted),autoFftPass2}){
   const auto dekker=withGeometry(source,n,256,false);
   const auto fma=withGeometry(source,n,256,true);
   if(compile("fir-fft[dekker]",dekker)==compile("fir-fft[fma]",fma))
    throw std::runtime_error("FIR FFT FMA and Dekker SPIR-V modules did not differ");
   count+=2;++fmaDistinct;
  }
 }
 // Compile all wideband stage shaders (generic + specialized FP32 and float-float).
 {
  using namespace blah2::wideband_stage;
  const auto rowSrc=[](std::string s,uint32_t len){
   s+="\nuint rowSlot(uint column){return column";
   s+=((len>=2u&&(len&(len-1u))==0u)?">>"+std::to_string(__builtin_ctz(len)):"/"+std::to_string(len));
   return s+"u;}\n";
  };
  compileBothFmaModes("wb-packed-decode",packedDecodeSource,count,fmaDistinct,false);
  compileBothFmaModes("wb-shared-pack",sharedPackSource,count,fmaDistinct,false);
  for(uint32_t len : {64u,256u,384u,512u}){
   compileBothFmaModes("wb-pack-"+std::to_string(len),rowSrc(packSource,len),count,fmaDistinct,false);
   compileBothFmaModes("wb-product-"+std::to_string(len),rowSrc(productSource,len),count,fmaDistinct,false);
   compileBothFmaModes("wb-shared-product-"+std::to_string(len),rowSrc(sharedProductSource,len),count,fmaDistinct,false);
   compileBothFmaModes("wb-folded-product-"+std::to_string(len),rowSrc(foldedProductSource,len),count,fmaDistinct,false);
   compileBothFmaModes("wb-folded-product-exact-"+std::to_string(len),rowSrc(foldedProductGlsl(true),len),count,fmaDistinct,false);
   compileBothFmaModes("wb-ff-folded-product-"+std::to_string(len),rowSrc(ffFoldedProductGlsl(),len),count,fmaDistinct,true);
  }
  compileBothFmaModes("wb-ff-shared-pack",ffSharedPackGlsl(),count,fmaDistinct,false);
  compileBothFmaModes("wb-ff-stockham",ffStockhamGlsl(),count,fmaDistinct,true);
  for(auto io : {FfIo::raw,FfIo::intermediate,FfIo::output}){
   compileBothFmaModes("wb-ff-single",ffSinglePassGlsl(io),count,fmaDistinct,true);
   compileBothFmaModes("wb-ff-4step1",ffFourStep1Glsl(io),count,fmaDistinct,true);
   compileBothFmaModes("wb-ff-4step2",ffFourStep2Glsl(io),count,fmaDistinct,true);
  }
  // Verify block phase cycle table reduction for 5-lane (385->49) and 3-lane (1025->33).
  {
   const auto checkTable=[](uint32_t rate,uint32_t hop,uint32_t overlap,const std::vector<double>& offsets,uint64_t expectOld,uint64_t expectNew){
    uint64_t oldSum=0,newSum=0;
    for(double off : offsets){
     const uint64_t mag=uint64_t(std::abs(off));
     const uint64_t P=rate/std::gcd<uint64_t>(rate,mag%rate);
     const uint64_t T=blockPhaseCycleLength(P,hop);
     oldSum+=P;newSum+=T;
     for(uint32_t b=0;b<512u;++b){
      const int64_t rel=int64_t(b)*int64_t(hop)-int64_t(overlap);
      const uint64_t ref=uint64_t(((rel%int64_t(P))+int64_t(P))%int64_t(P));
      const uint64_t got=blockPhaseTurnIndex(b%T,P,hop,overlap);
      if(got!=ref)throw std::runtime_error("Wideband block phase cycle index mismatch");
     }
    }
    if(oldSum!=expectOld||newSum!=expectNew)
     throw std::runtime_error("Wideband block phase cycle table size mismatch");
   };
   checkTable(30720000u,1160u,120u,{-12e6,-6e6,0.0,6e6,12e6},385u,49u);
   checkTable(24576000u,1952u,96u,{-6e6,0.0,6e6},1025u,33u);
  }
  // Verify SPIR-V NoContraction decorations cover every FP32 FMul/FSub/FAdd in foldedProductSource.
  {
   const auto spv=compile("wb-folded-product-nocontract",rowSrc(foldedProductSource,256u));
   std::vector<uint32_t> noContractIds;
   uint32_t fpOps=0u,fpOpsDecorated=0u;
   for(size_t pos=5;pos<spv.size();){
    const uint32_t wc=spv[pos]>>16u,op=spv[pos]&0xffffu;
    if(!wc||pos+wc>spv.size())throw std::runtime_error("Malformed SPIR-V in foldedProductSource");
    if(op==71u&&wc>=3u&&spv[pos+2]==42u)noContractIds.push_back(spv[pos+1]);
    pos+=wc;
   }
   for(size_t pos=5;pos<spv.size();){
    const uint32_t wc=spv[pos]>>16u,op=spv[pos]&0xffffu;
    if((op==129u||op==131u||op==133u)&&wc>=5u){
     ++fpOps;
     const uint32_t resId=spv[pos+2];
     if(std::find(noContractIds.begin(),noContractIds.end(),resId)!=noContractIds.end())++fpOpsDecorated;
    }
    pos+=wc;
   }
   if(fpOps<8u||fpOps!=fpOpsDecorated)
    throw std::runtime_error("foldedProductSource missing SPIR-V NoContraction on FP32 fold arithmetic");
  }
 }
 if(fmaDistinct<40)throw std::runtime_error("Unexpectedly few FMA-distinct SPIR-V shaders");
 {
  if(blah2::boundedFenceTimeoutNs(VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)!=15000000000ULL||
     blah2::boundedFenceTimeoutNs(VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)!=15000000000ULL||
     blah2::boundedFenceTimeoutNs(VK_PHYSICAL_DEVICE_TYPE_CPU)!=90000000000ULL)
   throw std::runtime_error("boundedFenceTimeoutNs device-class scaling mismatch");
  blah2::blah2_vk_quarantine::ContextQuarantine testQuarantine{};
  VkFence testFence=VK_NULL_HANDLE;
  if(testQuarantine.isTimedOut())
   throw std::runtime_error("ContextQuarantine unexpectedly started timed out");
  testQuarantine.markTimedOut(testFence);
  if(!testQuarantine.isTimedOut())
   throw std::runtime_error("ContextQuarantine::markTimedOut did not quarantine context");
 }
 // Bitwise regression check: float_float::packDoubleAsFfBits must match GLSL ff_from_f64_bits
 // bit-for-bit across ATSC step ratios, above-half residuals, signed zero, subnormals, and Inf/NaN.
 {
  auto checkBits=[](double v,uint32_t expHi,uint32_t expLo,const char* label){
   const auto [hi,lo]=float_float::packDoubleAsFfBits(v);
   if(hi!=expHi||lo!=expLo){
    throw std::runtime_error(std::string("ff_from_f64_bits bit mismatch for ")+label);
   }
  };
  auto f2u=[](float f){uint32_t u=0u;std::memcpy(&u,&f,4);return u;};
  // 1. Normal ATSC resample step: (4.5e6 * 684.0 / 286.0) / 6144000.0
  const double atscStep=(4.5e6*684.0/286.0)/6144000.0;
  checkBits(atscStep,f2u(1.7516663074493408f),f2u(-5.001787428682292e-9f),"atscStep");
  // 2. Above-half residual: 1.0 + 2^-23 - 2^-52 -> GLSL trunc hi + rem29 rounds up -> lo == 0
  const double nearUpper=1.0+std::ldexp(1.0,-23)-std::ldexp(1.0,-52);
  checkBits(nearUpper,f2u(1.0f+std::ldexp(1.0f,-23)),0x00000000u,"1+2^-23-2^-52");
  // 3. Halfway + 1 double ULP: 1.0 + 2^-24 + 2^-52 -> rem29=2^28+1 rounds to 2^28, even hi stays 1.0
  const double halfPlus=1.0+std::ldexp(1.0,-24)+std::ldexp(1.0,-52);
  checkBits(halfPlus,f2u(1.0f),f2u(std::ldexp(1.0f,-24)),"1+2^-24+2^-52");
  // 4. Signed zeros
  checkBits(0.0,0x00000000u,0x00000000u,"+0.0");
  checkBits(-0.0,0x80000000u,0x00000000u,"-0.0");
  // 5. Subnormals (double subnormal & float subnormal boundary)
  checkBits(std::numeric_limits<double>::denorm_min(),0x00000000u,0x00000000u,"+double_subnormal");
  checkBits(-std::numeric_limits<double>::denorm_min(),0x80000000u,0x00000000u,"-double_subnormal");
  checkBits(std::ldexp(1.0,-127),0x00400000u,0x00000000u,"2^-127_float_subnormal");
  checkBits(-std::ldexp(1.0,-149),0x80000001u,0x00000000u,"-2^-149_min_float_subnormal");
  checkBits(std::ldexp(1.0,-150),0x00000000u,0x00000000u,"2^-150_ties_to_zero");
  checkBits(std::ldexp(1.5,-150),0x00000001u,0x00000000u,"1.5*2^-150_rounds_to_subnormal");
  checkBits(std::ldexp(1.0,-126),0x00800000u,0x00000000u,"2^-126_min_normal");
  // 6. Inf / NaN / overflow
  checkBits(std::numeric_limits<double>::infinity(),0x7f800000u,0x00000000u,"+inf");
  checkBits(-std::numeric_limits<double>::infinity(),0xff800000u,0x00000000u,"-inf");
  checkBits(std::ldexp(1.0,128),0x7f800000u,0x00000000u,"overflow_+inf");
  const auto [nanHi,nanLo]=float_float::packDoubleAsFfBits(std::numeric_limits<double>::quiet_NaN());
  if((nanHi&0x7fc00000u)!=0x7fc00000u||nanLo!=0x00000000u)
   throw std::runtime_error("ff_from_f64_bits NaN mismatch");
 }
 glslang_finalize_process();std::cout<<"COMPLETE replay shader compile count="<<count<<" fma_distinct="<<fmaDistinct<<" gpu_execution=0\n";return 0;
 }catch(const std::exception& e){std::cerr<<"FAIL replay shaders: "<<e.what()<<'\n';return 1;}}
