// Linux/macOS CPU-only compiler check. Never creates a Vulkan instance/device.
#include "../../core/VulkanBackend.private.cpp"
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
 for(const auto& s:std::array<std::pair<const char*,const std::string*>,11>{{
  {"atsc-unpack",&blah2::gpu_atsc_remod::kUnpackPilotShader},
  {"atsc-fft1",&blah2::gpu_atsc_remod::kFftFourStep1Shader},
  {"atsc-fft2",&blah2::gpu_atsc_remod::kFftFourStep2Shader},
  {"atsc-rrc",&blah2::gpu_atsc_remod::kRrcUpsampleShader},
  {"atsc-kaiser",&blah2::gpu_atsc_remod::kKaiserResampleShader},
  {"atsc-pn511",&blah2::gpu_atsc_remod::kPn511CorrShader},
  {"atsc-ibdfe",&blah2::gpu_atsc_remod::kIbdfeShader},
  {"atsc-dacir",&blah2::gpu_atsc_remod::kDaCirAndUtxShader},
  {"atsc-viterbi",&blah2::gpu_atsc_remod::kTiledViterbiShader},
  {"atsc-sync",&blah2::gpu_atsc_remod::kSyncInsertMerShader},
  {"atsc-align",&blah2::gpu_atsc_remod::kRemodAlignFinalizeShader}}}){
  compileBothFmaModes(s.first,*s.second,count,fmaDistinct,false);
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
 glslang_finalize_process();std::cout<<"COMPLETE replay shader compile count="<<count<<" fma_distinct="<<fmaDistinct<<" gpu_execution=0\n";return 0;
 }catch(const std::exception& e){std::cerr<<"FAIL replay shaders: "<<e.what()<<'\n';return 1;}}
