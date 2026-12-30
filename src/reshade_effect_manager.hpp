#pragma once

#include "rendervulkan.hpp"
#include <optional>

namespace reshadefx
{
    struct module;
}

class ReshadeUniform;

struct ReshadeCombinedImageSampler
{
    VkSampler sampler;
    gamescope::Rc<CVulkanTexture> texture;
};

struct ReshadeEffectKey
{
	std::string path;

	uint32_t bufferWidth;
	uint32_t bufferHeight;
	GamescopeAppTextureColorspace bufferColorSpace;
    VkFormat bufferFormat;

	uint32_t techniqueIdx;

    bool operator==(const ReshadeEffectKey& other) const = default;
    bool operator!=(const ReshadeEffectKey& other) const = default;
};

enum ReshadeDescriptorSets
{
    GAMESCOPE_RESHADE_DESCRIPTOR_SET_UBO = 0,
    GAMESCOPE_RESHADE_DESCRIPTOR_SET_SAMPLED_IMAGES,
    GAMESCOPE_RESHADE_DESCRIPTOR_SET_STORAGE_IMAGES,

    GAMESCOPE_RESHADE_DESCRIPTOR_SET_COUNT,
};

namespace ReshadeEffectFlag
{
    static constexpr uint32_t AlwaysScanout = 1u << 0;
}
using ReshadeEffectFlags = uint32_t;

class ReshadeEffectPipeline
{
public:
    ReshadeEffectPipeline();
    ~ReshadeEffectPipeline();

    bool init(CVulkanDevice *device, const ReshadeEffectKey &key);
    void update(void *mappedBuffer);
    uint64_t execute(gamescope::Rc<CVulkanTexture> inImage, gamescope::Rc<CVulkanTexture> *outImage, VulkanTimelinePoint_t *pOutSignal = nullptr);

    const ReshadeEffectKey& key() const { return m_key; }
    reshadefx::module *module() { return m_module.get(); }

    ReshadeEffectFlags flags() const { return m_flags; }

    gamescope::Rc<CVulkanTexture> findTexture(std::string_view name);

private:
    static constexpr uint32_t kFrameSlots = 3;

    struct FrameSlot
    {
        std::optional<CVulkanCmdBuffer> cmdBuffer = std::nullopt;
        gamescope::PrivateRc<CVulkanTexture> rt;
        VkDescriptorSet descriptorSets[GAMESCOPE_RESHADE_DESCRIPTOR_SET_COUNT] = {};
        CVulkanTexture *lastInImage = nullptr;
        uint64_t lastSeqNo = 0;
    };

    struct ResolvedPass
    {
        bool isCompute = false;
        bool srgbWriteEnable = false;
        bool clearRenderTargets = false;
        uint32_t numVertices = 0;
        uint32_t dispatchX = 0;
        uint32_t dispatchY = 0;
        uint32_t dispatchZ = 0;
        uint32_t rtCount = 0;
        uint32_t maxRenderWidth = 0;
        uint32_t maxRenderHeight = 0;
        std::array<CVulkanTexture *, 8> rts{};
        std::array<bool, 8> isSlotRt{};
    };

    ReshadeEffectKey m_key;
    CVulkanDevice *m_device = nullptr;

	std::unique_ptr<reshadefx::module> m_module;
    std::vector<VkPipeline> m_pipelines;
    std::vector<ResolvedPass> m_resolvedPasses;
    std::vector<gamescope::PrivateRc<CVulkanTexture>> m_textures;
    std::vector<ReshadeCombinedImageSampler> m_samplers;
    std::vector<uint32_t> m_dynamicSamplerIndices;
    std::vector<std::shared_ptr<ReshadeUniform>> m_uniforms;

    std::array<FrameSlot, kFrameSlots> m_slots;
    uint32_t m_frameIdx = 0;
    uint32_t m_uboSize = 0;
    uint32_t m_uboStride = 0;

    VkBuffer m_buffer = VK_NULL_HANDLE;
    VkDeviceMemory m_bufferMemory = VK_NULL_HANDLE;
    void* m_mappedPtr = nullptr;

    std::shared_ptr<VulkanTimelineSemaphore_t> m_timelineSemaphore;
    uint64_t m_timelinePoint = 0;

    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_descriptorPool = VK_NULL_HANDLE;

    VkDescriptorSetLayout m_descriptorSetLayouts[GAMESCOPE_RESHADE_DESCRIPTOR_SET_COUNT] = {};

    ReshadeEffectFlags m_flags = 0;
};

class ReshadeEffectManager
{
public:
    ReshadeEffectManager();

    void init(CVulkanDevice *device);
    void clear();
    ReshadeEffectPipeline* pipeline(const ReshadeEffectKey &key);

private:
    ReshadeEffectKey m_lastKey{};
    std::unique_ptr<ReshadeEffectPipeline> m_lastPipeline;
    CVulkanDevice *m_device;
};

extern ReshadeEffectManager g_reshadeManager;


void reshade_effect_manager_set_uniform_variable(const char *key, uint8_t* value);
void reshade_effect_manager_set_effect(const char *path, std::function<void(const char*)> callback);
void reshade_effect_manager_enable_effect();
void reshade_effect_manager_disable_effect();