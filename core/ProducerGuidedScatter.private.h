#pragma once
// Include inside the resident Vulkan module after Buffer, Kernel and the packed
// op1 transaction. The submitting owner holds these buffers through its fence.
#include "CafScratchWorkspace.private.h"
class ProducerGuidedScatter {
    Context& context_;
    std::mutex mutex_;
    std::unique_ptr<Kernel> pipeline_;
    struct Push {
        uint32_t columns, rows, activeBase[3], denseMask;
    };
    static_assert(sizeof(Push)==24, "scatter push ABI");
    static void dependency(VkCommandBuffer cb, VkPipelineStageFlags from, VkAccessFlags source,
                           VkPipelineStageFlags to, VkAccessFlags target) {
        VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        barrier.srcAccessMask=source;
        barrier.dstAccessMask=target;
        vkCmdPipelineBarrier(cb,from,to,0,1,&barrier,0,nullptr,0,nullptr);
    }
public:
    explicit ProducerGuidedScatter(Context& context):context_(context){}
    class Transaction {
        using Host=integration::resident_guided::Transaction;
        using Row=integration::resident_guided::Row;
        static_assert(std::is_trivially_copyable<Row>::value && sizeof(Row)==20 &&
                      offsetof(Row,firstPoint)==4 && offsetof(Row,activeFirst)==8 &&
                      offsetof(Row,count)==12 && offsetof(Row,sampleFirst)==16,"scatter row ABI");
        ProducerGuidedScatter& owner_;
        std::unique_lock<std::mutex> exclusive_;
        const Host& tx_;
        Buffer& samples_;
        CafScratchBinding rows_,status_,readback_;
        Push push_{};
        bool recorded_=false;
    public:
        Transaction(ProducerGuidedScatter& owner,const Host& tx,Buffer& projected,
                    Buffer& samples,Buffer& meta,CafScratchWorkspace::Loan* loan=nullptr)
            :owner_(owner),exclusive_(owner.mutex_),tx_(tx),samples_(samples) {
            auto& ctx=owner.context_;
            const auto& geometry=tx.geometry;
            const auto& limits=ctx.candidate.properties.limits;
            const uint64_t sourceBytes=uint64_t(geometry.logicalPoints)*24;
            const uint64_t sampleBytes=uint64_t(geometry.sampleCount)*16;
            const uint64_t rowBytes=uint64_t(geometry.rows.size())*sizeof(Row);
            auto local=[&](const Buffer& b,uint64_t used) {
                return &b.context==&ctx && b.handle && (b.properties&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
                       b.bytes>=used && b.bytes<=limits.maxStorageBufferRange;
            };
            if(!geometry.columns || !sourceBytes || !sampleBytes || !rowBytes || rowBytes>65536 ||
               geometry.logicalPoints>UINT32_MAX/6u || geometry.rows.size()>384 ||
               geometry.rows.size()>limits.maxComputeWorkGroupCount[0] ||
               limits.maxComputeWorkGroupSize[0]<128 || limits.maxComputeWorkGroupInvocations<128 ||
               limits.maxPushConstantsSize<sizeof(Push) || limits.maxPerStageDescriptorStorageBuffers<5 ||
               limits.maxDescriptorSetStorageBuffers<5 || rowBytes>limits.maxStorageBufferRange ||
               !local(projected,sourceBytes) || !local(samples,sampleBytes) ||
               !local(meta,uint64_t(tx.dispatch.metadata.size())*4) || projected.handle==samples.handle ||
               projected.handle==meta.handle || samples.handle==meta.handle)
                throw std::invalid_argument("Resident projected/guided bindings");
            push_.columns=geometry.columns;
            push_.rows=uint32_t(geometry.rows.size());
            // Use the same metadata field read by the original op1 shader.
            for(const auto& bank:tx.dispatch.banks) {
                const uint32_t slot=bank.slot;
                const uint64_t base=bank.push.metadataBase;
                if(slot>=3 || base+550>=tx.dispatch.metadata.size())
                    throw std::invalid_argument("Resident active index header");
                if(geometry.banks[slot].dense)push_.denseMask|=1u<<slot;
                else {
                    const uint64_t active=base+tx.dispatch.metadata[base+550];
                    if(active+geometry.banks[slot].outputs>tx.dispatch.metadata.size())
                        throw std::invalid_argument("Resident active index extent");
                    push_.activeBase[slot]=uint32_t(active);
                }
            }
            rows_.bind(loan,CafScratchWorkspace::scatterRows,ctx,rowBytes,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            status_.bind(loan,CafScratchWorkspace::scatterStatus,ctx,8,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            readback_.bind(loan,CafScratchWorkspace::statusReadback,ctx,8,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                         VK_MEMORY_PROPERTY_HOST_CACHED_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            const std::vector<Buffer*> bindings{&projected,rows_.get(),&meta,&samples,status_.get()};
            if(owner_.pipeline_)owner_.pipeline_->bindBuffers(bindings);
            else owner_.pipeline_=std::make_unique<Kernel>(ctx,producerGuidedScatterSource,bindings,sizeof(Push));
        }
        Transaction(const Transaction&)=delete;
        Transaction& operator=(const Transaction&)=delete;
        uint64_t rowUploadBytes() const {return rows_->bytes;}
        uint64_t controlAllocationBytes() const {
            return rows_->allocationBytes+status_->allocationBytes+readback_->allocationBytes;
        }
        void append(VkCommandBuffer cb) {
            if(recorded_)throw std::logic_error("Resident scatter recorded twice");
            const uint32_t initial[2]={0,UINT32_MAX};
            vkCmdUpdateBuffer(cb,rows_->handle,0,rows_->bytes,tx_.geometry.rows.data());
            vkCmdUpdateBuffer(cb,status_->handle,0,sizeof(initial),initial);
            vkCmdFillBuffer(cb,samples_.handle,0,uint64_t(tx_.geometry.sampleCount)*16,0);
            dependency(cb,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_ACCESS_SHADER_WRITE_BIT|VK_ACCESS_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT);
            owner_.pipeline_->appendWide(cb,push_,push_.rows*128);
            dependency(cb,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_TRANSFER_READ_BIT);
            const VkBufferCopy copy{0,0,8};
            vkCmdCopyBuffer(cb,status_->handle,readback_->handle,1,&copy);
            dependency(cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_READ_BIT);
            recorded_=true;
        }
        // Requires successful completion of the enclosing queue submission.
        bool acceptedAfterFence() const {
            if(!recorded_)throw std::logic_error("Resident scatter has no recorded commands");
            readback_->invalidate(0,8);
            uint32_t status[2];
            std::memcpy(status,readback_->mapped,sizeof(status));
            return status[0]==0 && status[1]==UINT32_MAX;
        }
    };
};
