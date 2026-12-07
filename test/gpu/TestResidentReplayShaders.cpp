// Linux CPU-only compiler check. Never creates a Vulkan instance/device.
#include "../../core/VulkanBackend.private.cpp"
namespace {
void compile(const std::string& name,const std::string& source){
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
 if(!glslang_program_SPIRV_get_size(program.get()))throw std::runtime_error("SPIR-V generation failed");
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
 unsigned count=0;
 for(const auto& shader:std::array<std::pair<const char*,const char*>,5>{{
  {"surveillance-cast",blah2::gpu_resident::surveillanceSource},
  {"surveillance-subtract",blah2::gpu_resident::subtractSource},
  {"surveillance-pack",blah2::gpu_resident::surveillancePackSource},
  {"surveillance-subtract-pack",blah2::gpu_resident::subtractPackSource},
  {"presentation-downsample",blah2::gpu_resident::presentationDownsampleSource}}}){
  compile(shader.first,shader.second);++count;
 }
 for(const auto& shader:blah2::gpu_reference::shaderSources()){
  compile("reference-"+shader.first,shader.second);++count;
 }
 for(const auto& shader:blah2::gpu_tracker::shaderSources()){
   compile("tracker-"+shader.first,shader.second);++count;
  }
 for(bool replay:{false,true}){
  for(const auto& shader:blah2::gpu_postprocess::shaderSources(replay)){compile(shader.first,shader.second);++count;}
  for(const auto& shader:blah2::gpu_postprocess::shaderSources(replay,64))if(shader.first=="tbd"){
   compile("tbd-64",shader.second);++count;}
  for(bool coherent:{false,true})for(bool selected:{false,true}){
   if(selected&&!coherent){
    try{blah2::gpu_resident::fusionShader(coherent,replay,selected);
     throw std::runtime_error("Noncoherent selected phasor accepted");}
    catch(const std::invalid_argument&){}continue;
   }
   const auto source=blah2::gpu_resident::fusionShader(coherent,replay,selected);
   if(!replay&&!selected&&source!=(coherent?blah2::gpu_resident::coherentFusionSourceStr:blah2::gpu_resident::fusionSourceStr))
    throw std::runtime_error("Default-off fusion source changed");
   compile("fusion",source);++count;}
 }
 glslang_finalize_process();std::cout<<"COMPLETE replay shader compile count="<<count<<" gpu_execution=0\n";return 0;
 }catch(const std::exception& e){std::cerr<<"FAIL replay shaders: "<<e.what()<<'\n';return 1;}}
