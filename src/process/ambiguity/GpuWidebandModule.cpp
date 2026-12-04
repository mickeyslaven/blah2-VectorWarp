#define VECTORWARP_GPU_FP32_MODULE 1
#include "../../../core/VulkanBackend.private.cpp"
#undef VECTORWARP_GPU_FP32_MODULE

#include "../../../core/GpuWidebandStage.private.h"
extern "C" blah2::wideband_gpu::Backend* blah2_gpu_create_wideband(unsigned abi,const blah2::wideband_gpu::Config* config,const char* requested){if(abi!=blah2::wideband_gpu::moduleAbi||!config)throw std::runtime_error("Wideband GPU module version mismatch");blah2::wideband_gpu::Plan qualification(*config);if(!qualification.runtimeSelectable())throw std::runtime_error(qualification.runtimeBlockReason());auto instance=std::make_shared<blah2::Instance>();std::string reason="No compatible wideband GPU";const std::string selection=requested?requested:"auto";for(const auto& candidate:blah2::enumerate(*instance)){if(selection!="auto"&&selection!=candidate.info.id)continue;try{return new blah2::wideband_stage::VulkanWideband(instance,candidate,*config);}catch(const std::exception&e){reason=e.what();}}throw std::runtime_error(reason);}
