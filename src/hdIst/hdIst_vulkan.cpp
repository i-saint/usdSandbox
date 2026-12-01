#include "hdIst_vulkan.h"
#include "hdIst_point_vert_spv.h"
#include "hdIst_point_frag_spv.h"

#include "pxr/base/tf/diagnostic.h"

#include <vulkan/vulkan.h>
#include <algorithm>
#include <cstring>
#include <limits>

PXR_NAMESPACE_OPEN_SCOPE

namespace {

class VulkanPointRenderer final : public HdIstVulkanRenderer
{
public:
    VulkanPointRenderer() { _valid = _CreateDevice(); }
    ~VulkanPointRenderer() override
    {
        if (_device) {
            vkDeviceWaitIdle(_device);
            if (_commandPool) vkDestroyCommandPool(_device, _commandPool, nullptr);
            vkDestroyDevice(_device, nullptr);
        }
        if (_instance) vkDestroyInstance(_instance, nullptr);
    }

    bool Render(VtVec3fArray const& points, GfMatrix4d const& mvp,
                std::uint32_t width, std::uint32_t height,
                std::vector<std::uint8_t>* rgba) override
    {
        if (!_valid || !rgba || width == 0 || height == 0 || points.empty()) return false;
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory imageMemory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkRenderPass renderPass = VK_NULL_HANDLE;
        VkFramebuffer framebuffer = VK_NULL_HANDLE;
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
        VkDescriptorSetLayout descriptorLayout = VK_NULL_HANDLE;
        VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
        VkDescriptorSet descriptorSet = VK_NULL_HANDLE;
        VkBuffer vertexBuffer = VK_NULL_HANDLE, uniformBuffer = VK_NULL_HANDLE, readback = VK_NULL_HANDLE;
        VkDeviceMemory vertexMemory = VK_NULL_HANDLE, uniformMemory = VK_NULL_HANDLE, readbackMemory = VK_NULL_HANDLE;
        VkCommandBuffer command = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        bool ok = false;

        auto destroy = [&]() {
            if (fence) vkDestroyFence(_device, fence, nullptr);
            if (command) vkFreeCommandBuffers(_device, _commandPool, 1, &command);
            if (readback) vkDestroyBuffer(_device, readback, nullptr);
            if (readbackMemory) vkFreeMemory(_device, readbackMemory, nullptr);
            if (uniformBuffer) vkDestroyBuffer(_device, uniformBuffer, nullptr);
            if (uniformMemory) vkFreeMemory(_device, uniformMemory, nullptr);
            if (vertexBuffer) vkDestroyBuffer(_device, vertexBuffer, nullptr);
            if (vertexMemory) vkFreeMemory(_device, vertexMemory, nullptr);
            if (descriptorPool) vkDestroyDescriptorPool(_device, descriptorPool, nullptr);
            if (pipeline) vkDestroyPipeline(_device, pipeline, nullptr);
            if (pipelineLayout) vkDestroyPipelineLayout(_device, pipelineLayout, nullptr);
            if (descriptorLayout) vkDestroyDescriptorSetLayout(_device, descriptorLayout, nullptr);
            if (framebuffer) vkDestroyFramebuffer(_device, framebuffer, nullptr);
            if (renderPass) vkDestroyRenderPass(_device, renderPass, nullptr);
            if (view) vkDestroyImageView(_device, view, nullptr);
            if (image) vkDestroyImage(_device, image, nullptr);
            if (imageMemory) vkFreeMemory(_device, imageMemory, nullptr);
        };

        VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
        imageInfo.extent = {width, height, 1};
        imageInfo.mipLevels = 1; imageInfo.arrayLayers = 1;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (!_Check(vkCreateImage(_device, &imageInfo, nullptr, &image))) { destroy(); return false; }
        VkMemoryRequirements imageReq{}; vkGetImageMemoryRequirements(_device, image, &imageReq);
        if (!_Allocate(imageReq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, imageMemory) ||
            !_Check(vkBindImageMemory(_device, image, imageMemory, 0))) { destroy(); return false; }

        VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        viewInfo.image = image; viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D; viewInfo.format = imageInfo.format;
        viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (!_Check(vkCreateImageView(_device, &viewInfo, nullptr, &view))) { destroy(); return false; }

        VkAttachmentDescription attachment{};
        attachment.format = imageInfo.format; attachment.samples = VK_SAMPLE_COUNT_1_BIT;
        attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        attachment.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        VkAttachmentReference colorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription subpass{}; subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1; subpass.pColorAttachments = &colorRef;
        VkRenderPassCreateInfo rpInfo{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        rpInfo.attachmentCount = 1; rpInfo.pAttachments = &attachment; rpInfo.subpassCount = 1; rpInfo.pSubpasses = &subpass;
        if (!_Check(vkCreateRenderPass(_device, &rpInfo, nullptr, &renderPass))) { destroy(); return false; }
        VkFramebufferCreateInfo fbInfo{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fbInfo.renderPass = renderPass; fbInfo.attachmentCount = 1; fbInfo.pAttachments = &view; fbInfo.width = width; fbInfo.height = height; fbInfo.layers = 1;
        if (!_Check(vkCreateFramebuffer(_device, &fbInfo, nullptr, &framebuffer))) { destroy(); return false; }

        VkDescriptorSetLayoutBinding cameraBinding{}; cameraBinding.binding = 0; cameraBinding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; cameraBinding.descriptorCount = 1; cameraBinding.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        VkDescriptorSetLayoutCreateInfo dlInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO}; dlInfo.bindingCount = 1; dlInfo.pBindings = &cameraBinding;
        if (!_Check(vkCreateDescriptorSetLayout(_device, &dlInfo, nullptr, &descriptorLayout))) { destroy(); return false; }
        VkPipelineLayoutCreateInfo plInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO}; plInfo.setLayoutCount = 1; plInfo.pSetLayouts = &descriptorLayout;
        if (!_Check(vkCreatePipelineLayout(_device, &plInfo, nullptr, &pipelineLayout))) { destroy(); return false; }

        VkShaderModule vert = _Shader(kHdIstPointVertSpv, sizeof(kHdIstPointVertSpv));
        VkShaderModule frag = _Shader(kHdIstPointFragSpv, sizeof(kHdIstPointFragSpv));
        if (!vert || !frag) { if (vert) vkDestroyShaderModule(_device, vert, nullptr); if (frag) vkDestroyShaderModule(_device, frag, nullptr); destroy(); return false; }
        VkPipelineShaderStageCreateInfo stages[2]{};
        for (auto& s : stages) s.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT; stages[0].module = vert; stages[0].pName = "main";
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; stages[1].module = frag; stages[1].pName = "main";
        VkVertexInputBindingDescription binding{0, sizeof(GfVec3f), VK_VERTEX_INPUT_RATE_VERTEX};
        VkVertexInputAttributeDescription attribute{0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0};
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO}; vi.vertexBindingDescriptionCount = 1; vi.pVertexBindingDescriptions = &binding; vi.vertexAttributeDescriptionCount = 1; vi.pVertexAttributeDescriptions = &attribute;
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO}; ia.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        VkViewport viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1}; VkRect2D scissor{{0, 0}, {width, height}};
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO}; vp.viewportCount = 1; vp.pViewports = &viewport; vp.scissorCount = 1; vp.pScissors = &scissor;
        VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO}; raster.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO}; ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState blend{}; blend.blendEnable = VK_TRUE; blend.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA; blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE; blend.colorBlendOp = VK_BLEND_OP_ADD; blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA; blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE; blend.alphaBlendOp = VK_BLEND_OP_ADD; blend.colorWriteMask = 0xf;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO}; cb.attachmentCount = 1; cb.pAttachments = &blend;
        VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO}; gp.stageCount = 2; gp.pStages = stages; gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia; gp.pViewportState = &vp; gp.pRasterizationState = &raster; gp.pMultisampleState = &ms; gp.pColorBlendState = &cb; gp.layout = pipelineLayout; gp.renderPass = renderPass;
        if (!_Check(vkCreateGraphicsPipelines(_device, VK_NULL_HANDLE, 1, &gp, nullptr, &pipeline))) { vkDestroyShaderModule(_device, vert, nullptr); vkDestroyShaderModule(_device, frag, nullptr); destroy(); return false; }
        vkDestroyShaderModule(_device, vert, nullptr); vkDestroyShaderModule(_device, frag, nullptr);

        const VkDeviceSize vertexSize = points.size() * sizeof(GfVec3f);
        if (!_Buffer(vertexSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, vertexBuffer, vertexMemory) ||
            !_Buffer(64, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, uniformBuffer, uniformMemory) ||
            !_Buffer(static_cast<VkDeviceSize>(width) * height * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, readback, readbackMemory)) { destroy(); return false; }
        void* mapped = nullptr; vkMapMemory(_device, vertexMemory, 0, vertexSize, 0, &mapped); std::memcpy(mapped, points.data(), static_cast<size_t>(vertexSize)); vkUnmapMemory(_device, vertexMemory);
        float matrix[16]{}; for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) matrix[r * 4 + c] = static_cast<float>(mvp[r][c]);
        vkMapMemory(_device, uniformMemory, 0, 64, 0, &mapped); std::memcpy(mapped, matrix, sizeof(matrix)); vkUnmapMemory(_device, uniformMemory);
        VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}; VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO}; dp.maxSets = 1; dp.poolSizeCount = 1; dp.pPoolSizes = &poolSize;
        if (!_Check(vkCreateDescriptorPool(_device, &dp, nullptr, &descriptorPool))) { destroy(); return false; }
        VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO}; da.descriptorPool = descriptorPool; da.descriptorSetCount = 1; da.pSetLayouts = &descriptorLayout;
        if (!_Check(vkAllocateDescriptorSets(_device, &da, &descriptorSet))) { destroy(); return false; }
        VkDescriptorBufferInfo db{uniformBuffer, 0, 64}; VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}; write.dstSet = descriptorSet; write.dstBinding = 0; write.descriptorCount = 1; write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; write.pBufferInfo = &db; vkUpdateDescriptorSets(_device, 1, &write, 0, nullptr);

        VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO}; ca.commandPool = _commandPool; ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ca.commandBufferCount = 1;
        if (!_Check(vkAllocateCommandBuffers(_device, &ca, &command))) { destroy(); return false; }
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; vkBeginCommandBuffer(command, &begin);
        VkClearValue clear{}; VkRenderPassBeginInfo renderBegin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO}; renderBegin.renderPass = renderPass; renderBegin.framebuffer = framebuffer; renderBegin.renderArea.extent = {width, height}; renderBegin.clearValueCount = 1; renderBegin.pClearValues = &clear; vkCmdBeginRenderPass(command, &renderBegin, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline); vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout, 0, 1, &descriptorSet, 0, nullptr); VkDeviceSize offset = 0; vkCmdBindVertexBuffers(command, 0, 1, &vertexBuffer, &offset); vkCmdDraw(command, static_cast<uint32_t>(points.size()), 1, 0, 0); vkCmdEndRenderPass(command);
        VkBufferImageCopy copy{}; copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; copy.imageExtent = {width, height, 1}; vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &copy);
        vkEndCommandBuffer(command); VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO}; submit.commandBufferCount = 1; submit.pCommandBuffers = &command; VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; vkCreateFence(_device, &fi, nullptr, &fence); vkQueueSubmit(_queue, 1, &submit, fence); if (!_Check(vkWaitForFences(_device, 1, &fence, VK_TRUE, std::numeric_limits<std::uint64_t>::max()))) { destroy(); return false; }
        rgba->resize(static_cast<size_t>(width) * height * 4); vkMapMemory(_device, readbackMemory, 0, rgba->size(), 0, &mapped); std::memcpy(rgba->data(), mapped, rgba->size()); vkUnmapMemory(_device, readbackMemory); ok = true; destroy(); return ok;
    }

private:
    bool _valid = false; VkInstance _instance = VK_NULL_HANDLE; VkPhysicalDevice _physical = VK_NULL_HANDLE; VkDevice _device = VK_NULL_HANDLE; VkQueue _queue = VK_NULL_HANDLE; uint32_t _queueFamily = 0; VkCommandPool _commandPool = VK_NULL_HANDLE;
    static bool _Check(VkResult r) { return r == VK_SUCCESS; }
    uint32_t _MemoryType(uint32_t bits, VkMemoryPropertyFlags flags) { VkPhysicalDeviceMemoryProperties p{}; vkGetPhysicalDeviceMemoryProperties(_physical, &p); for (uint32_t i=0;i<p.memoryTypeCount;++i) if ((bits&(1u<<i)) && (p.memoryTypes[i].propertyFlags&flags)==flags) return i; return UINT32_MAX; }
    bool _Allocate(VkMemoryRequirements const& req, VkMemoryPropertyFlags flags, VkDeviceMemory& memory) { VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; a.allocationSize=req.size; a.memoryTypeIndex=_MemoryType(req.memoryTypeBits,flags); return a.memoryTypeIndex != UINT32_MAX && _Check(vkAllocateMemory(_device,&a,nullptr,&memory)); }
    bool _Buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags flags, VkBuffer& b, VkDeviceMemory& m) { VkBufferCreateInfo i{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; i.size=size; i.usage=usage; i.sharingMode=VK_SHARING_MODE_EXCLUSIVE; if (!_Check(vkCreateBuffer(_device,&i,nullptr,&b))) return false; VkMemoryRequirements r{}; vkGetBufferMemoryRequirements(_device,b,&r); return _Allocate(r,flags,m) && _Check(vkBindBufferMemory(_device,b,m,0)); }
    VkShaderModule _Shader(std::uint32_t const* code, size_t size) { VkShaderModuleCreateInfo i{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO}; i.codeSize=size; i.pCode=code; VkShaderModule m=VK_NULL_HANDLE; return _Check(vkCreateShaderModule(_device,&i,nullptr,&m)) ? m : VK_NULL_HANDLE; }
    bool _CreateDevice() {
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.pApplicationName="hdIst"; app.apiVersion=VK_API_VERSION_1_0; VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ii.pApplicationInfo=&app; if (!_Check(vkCreateInstance(&ii,nullptr,&_instance))) return false;
        uint32_t count=0; vkEnumeratePhysicalDevices(_instance,&count,nullptr); if (!count) return false; std::vector<VkPhysicalDevice> devices(count); vkEnumeratePhysicalDevices(_instance,&count,devices.data());
        for (auto d: devices) {
            VkPhysicalDeviceFeatures features{};
            vkGetPhysicalDeviceFeatures(d, &features);
            if (!features.largePoints) continue;
            uint32_t qc=0; vkGetPhysicalDeviceQueueFamilyProperties(d,&qc,nullptr); std::vector<VkQueueFamilyProperties> q(qc); vkGetPhysicalDeviceQueueFamilyProperties(d,&qc,q.data());
            for(uint32_t i=0;i<qc;++i) if(q[i].queueFlags&VK_QUEUE_GRAPHICS_BIT){_physical=d;_queueFamily=i;break;}
            if(_physical)break;
        }
        if(!_physical) {
            TF_RUNTIME_ERROR("HdIst Vulkan requires a graphics device with largePoints support.");
            return false;
        }
        VkPhysicalDeviceFeatures enabledFeatures{};
        enabledFeatures.largePoints = VK_TRUE;
        float priority=1; VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}; qi.queueFamilyIndex=_queueFamily; qi.queueCount=1; qi.pQueuePriorities=&priority; VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO}; di.queueCreateInfoCount=1; di.pQueueCreateInfos=&qi; di.pEnabledFeatures=&enabledFeatures; if(!_Check(vkCreateDevice(_physical,&di,nullptr,&_device)))return false; vkGetDeviceQueue(_device,_queueFamily,0,&_queue); VkCommandPoolCreateInfo cp{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; cp.queueFamilyIndex=_queueFamily; cp.flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; return _Check(vkCreateCommandPool(_device,&cp,nullptr,&_commandPool));
    }
};

} // namespace

std::shared_ptr<HdIstVulkanRenderer> CreateHdIstVulkanRenderer()
{
    auto renderer = std::make_shared<VulkanPointRenderer>();
    return renderer;
}

PXR_NAMESPACE_CLOSE_SCOPE
