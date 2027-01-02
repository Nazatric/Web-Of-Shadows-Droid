//
// plume
//
// Copyright (c) 2024 renderbag and contributors. All rights reserved.
// Licensed under the MIT license. See LICENSE file for details.
//

#define VMA_IMPLEMENTATION
// A PS5 title whose template compiles volk already defines
// PLUME_NO_VOLK_IMPLEMENTATION: one volk per program
#if !defined(PLUME_NO_VOLK_IMPLEMENTATION)
#define VOLK_IMPLEMENTATION
#endif

#include "plume_vulkan.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <climits>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <unordered_map>
#if defined(__ANDROID__)
#include <dlfcn.h>
#if defined(WOS_HAVE_ADRENOTOOLS)
#include <adrenotools/driver.h>
#endif
#endif

#if PLUME_SDL_VULKAN_ENABLED
#   include <SDL3/SDL_init.h>
#endif

#if DLSS_ENABLED
#   include "render/plume_dlss.h"
#endif

#ifndef NDEBUG
#   define VULKAN_VALIDATION_LAYER_ENABLED
#   define VULKAN_OBJECT_NAMES_ENABLED
#endif

// TODO:
// - Fix resource pools.

namespace {
    // Async-signal-safe per-thread breadcrumb so CrashSignalHandler reports the exact Vulkan call
    // running (or most recently returned) when a driver SIGSEGV/SIGABRT hits.
    thread_local const char *g_last_vk_op = "none";
    thread_local int g_last_vk_in_call = 0;

    struct VkCallScope {
        explicit VkCallScope(const char *op) noexcept {
            g_last_vk_op = op;
            g_last_vk_in_call = 1;
        }
        ~VkCallScope() noexcept {
            g_last_vk_in_call = 0;
        }
    };
}  // namespace

extern "C" const char *plume_last_vk_op() noexcept {
    return g_last_vk_op;
}

extern "C" int plume_last_vk_in_call() noexcept {
    return g_last_vk_in_call;
}

namespace plume {
    static bool isStockAdrenoVulkanDevice(const VulkanDevice *device) {
#if defined(__ANDROID__)
        return device != nullptr &&
               device->physicalDeviceProperties.vendorID == 0x5143 &&
               !isAndroidCustomDriverActive();
#else
        (void)device;
        return false;
#endif
    }

    // WoS port: Qualcomm's stock Adreno GLNext driver and Imagination PowerVR's libufwriter.so
    // (0x1010, e.g. Dimensity 7025 BXM-8-256) are not safe to drive concurrently during shader
    // compilation / pipeline creation. Serialize shader & pipeline creation on both; custom
    // drivers (Turnip/PurpleVK) and Mali stay parallel.
    static bool shouldSerializePipelineCreation(const VulkanDevice *device) {
        return isStockAdrenoVulkanDevice(device) ||
               (device != nullptr && device->physicalDeviceProperties.vendorID == 0x1010);
    }

    // Older stock Adreno GLNext driver build 0x801f6000 (seen on 618 and 640) still crashes in
    // QGLCCompileToIRShader on two exact baked shader pairs even after specialization baking and
    // RelaxedPrecision stripping. Skip only those pairs on that driver build; newer stock Adreno
    // builds and custom drivers still create them.
    static bool isAffectedStockAdrenoGLNextCrashDriver(const VulkanDevice *device) {
#if defined(__ANDROID__)
        return device != nullptr &&
               device->physicalDeviceProperties.vendorID == 0x5143 &&
               device->physicalDeviceProperties.driverVersion == 0x801f6000 &&
               !isAndroidCustomDriverActive();
#else
        (void)device;
        return false;
#endif
    }

    namespace {
        std::atomic<VulkanLogCallback> g_vulkanLogCallback{nullptr};
    }

    void setVulkanLogCallback(VulkanLogCallback callback) {
        g_vulkanLogCallback.store(callback, std::memory_order_release);
    }

    static void logVulkanDiagnostic(const char *format, ...) {
        char buffer[1024];
        va_list args;
        va_start(args, format);
        vsnprintf(buffer, sizeof(buffer), format, args);
        va_end(args);
        const VulkanLogCallback callback = g_vulkanLogCallback.load(std::memory_order_acquire);
        if (callback != nullptr) {
            callback(buffer);
        }
        fprintf(stderr, "%s\n", buffer);
        fflush(stderr);
    }

    // Backend constants.

    // Required buffer alignment for acceleration structures.
    static const uint64_t AccelerationStructureBufferAlignment = 256;

    // Required buffer alignment for shader binding table.
    static const uint64_t ShaderBindingTableAlignment = 256;

    // Controls the maximum amount of native queues the backend will create per queue family.
    // Command queues are created as virtual queues on top of the native queues provided by Vulkan,
    // so they're not under the limit set by the the device or the backend.
    static const uint32_t MaxQueuesPerFamilyCount = 4;

    // Required extensions.

    static const std::unordered_set<std::string> RequiredInstanceExtensions = {
        VK_KHR_SURFACE_EXTENSION_NAME,
#   ifdef VULKAN_OBJECT_NAMES_ENABLED
        VK_EXT_DEBUG_UTILS_EXTENSION_NAME,
#   endif
#   if defined(_WIN64)
        VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
#   elif defined(__ANDROID__)
        VK_KHR_ANDROID_SURFACE_EXTENSION_NAME,
#   elif defined(__PROSPERO__)
        VK_KHR_DISPLAY_EXTENSION_NAME,
#   elif defined(__linux__)
#   if !defined(PLUME_SDL_VULKAN_ENABLED)
        VK_KHR_XLIB_SURFACE_EXTENSION_NAME,
#   endif
#   elif defined(__APPLE__)
        VK_EXT_METAL_SURFACE_EXTENSION_NAME,
#   endif
    };

    static const std::unordered_set<std::string> OptionalInstanceExtensions = {
#   if defined(__APPLE__)
        // Tells the system Vulkan loader to enumerate portability drivers, if supported.
        VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME,
#   endif
    };
    
    static const std::unordered_set<std::string> RequiredDeviceExtensions = {
        VK_KHR_SWAPCHAIN_EXTENSION_NAME,
    };
    
    static const std::unordered_set<std::string> OptionalDeviceExtensions = {
        VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME,
        VK_EXT_SCALAR_BLOCK_LAYOUT_EXTENSION_NAME,
        VK_EXT_ROBUSTNESS_2_EXTENSION_NAME,
        VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME,
        VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME,
        VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
        VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME,
        VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME,
        VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
        VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME,
        VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME,
        VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME,
        VK_KHR_PRESENT_ID_EXTENSION_NAME,
        VK_KHR_PRESENT_WAIT_EXTENSION_NAME,
        VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME,
        VK_EXT_FILTER_CUBIC_EXTENSION_NAME,
        VK_IMG_FILTER_CUBIC_EXTENSION_NAME,
        // Vulkan spec requires this to be enabled if supported by the driver.
        VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME,
    };

    // Common functions.

    static uint32_t roundUp(uint32_t value, uint32_t powerOf2Alignment) {
        return (value + powerOf2Alignment - 1) & ~(powerOf2Alignment - 1);
    }

    static uint64_t roundUp(uint64_t value, uint64_t powerOf2Alignment) {
        return (value + powerOf2Alignment - 1) & ~(powerOf2Alignment - 1);
    }

    VkFormat toVk(RenderFormat format) {
        switch (format) {
        case RenderFormat::UNKNOWN:
            return VK_FORMAT_UNDEFINED;
        case RenderFormat::R32G32B32A32_TYPELESS:
            return VK_FORMAT_R32G32B32A32_SFLOAT;
        case RenderFormat::R32G32B32A32_FLOAT:
            return VK_FORMAT_R32G32B32A32_SFLOAT;
        case RenderFormat::R32G32B32A32_UINT:
            return VK_FORMAT_R32G32B32A32_UINT;
        case RenderFormat::R32G32B32A32_SINT:
            return VK_FORMAT_R32G32B32A32_SINT;
        case RenderFormat::R32G32B32_TYPELESS:
            return VK_FORMAT_R32G32B32_SFLOAT;
        case RenderFormat::R32G32B32_FLOAT:
            return VK_FORMAT_R32G32B32_SFLOAT;
        case RenderFormat::R32G32B32_UINT:
            return VK_FORMAT_R32G32B32_UINT;
        case RenderFormat::R32G32B32_SINT:
            return VK_FORMAT_R32G32B32_SINT;
        case RenderFormat::R16G16B16A16_TYPELESS:
            return VK_FORMAT_R16G16B16A16_SFLOAT;
        case RenderFormat::R16G16B16A16_FLOAT:
            return VK_FORMAT_R16G16B16A16_SFLOAT;
        case RenderFormat::R16G16B16A16_UNORM:
            return VK_FORMAT_R16G16B16A16_UNORM;
        case RenderFormat::R16G16B16A16_UINT:
            return VK_FORMAT_R16G16B16A16_UINT;
        case RenderFormat::R16G16B16A16_SNORM:
            return VK_FORMAT_R16G16B16A16_SNORM;
        case RenderFormat::R16G16B16A16_SINT:
            return VK_FORMAT_R16G16B16A16_SINT;
        case RenderFormat::R32G32_TYPELESS:
            return VK_FORMAT_R32G32_SFLOAT;
        case RenderFormat::R32G32_FLOAT:
            return VK_FORMAT_R32G32_SFLOAT;
        case RenderFormat::R8G8B8A8_TYPELESS:
            return VK_FORMAT_R8G8B8A8_UNORM;
        case RenderFormat::R8G8B8A8_UNORM:
            return VK_FORMAT_R8G8B8A8_UNORM;
        case RenderFormat::R8G8B8A8_UNORM_SRGB:
            return VK_FORMAT_R8G8B8A8_SRGB;
        case RenderFormat::R8G8B8A8_UINT:
            return VK_FORMAT_R8G8B8A8_UINT;
        case RenderFormat::R8G8B8A8_SNORM:
            return VK_FORMAT_R8G8B8A8_SNORM;
        case RenderFormat::R8G8B8A8_SINT:
            return VK_FORMAT_R8G8B8A8_SINT;
        case RenderFormat::B8G8R8A8_UNORM:
            return VK_FORMAT_B8G8R8A8_UNORM;
        case RenderFormat::R16G16_TYPELESS:
            return VK_FORMAT_R16G16_SFLOAT;
        case RenderFormat::R16G16_FLOAT:
            return VK_FORMAT_R16G16_SFLOAT;
        case RenderFormat::R16G16_UNORM:
            return VK_FORMAT_R16G16_UNORM;
        case RenderFormat::R16G16_UINT:
            return VK_FORMAT_R16G16_UINT;
        case RenderFormat::R16G16_SNORM:
            return VK_FORMAT_R16G16_SNORM;
        case RenderFormat::R16G16_SINT:
            return VK_FORMAT_R16G16_SINT;
        case RenderFormat::R32_TYPELESS:
            return VK_FORMAT_R32_SFLOAT;
        case RenderFormat::D32_FLOAT:
            return VK_FORMAT_D32_SFLOAT;
        case RenderFormat::D32_FLOAT_S8_UINT:
            return VK_FORMAT_D32_SFLOAT_S8_UINT;
        case RenderFormat::R32_FLOAT:
            return VK_FORMAT_R32_SFLOAT;
        case RenderFormat::R32_UINT:
            return VK_FORMAT_R32_UINT;
        case RenderFormat::R32_SINT:
            return VK_FORMAT_R32_SINT;
        case RenderFormat::R8G8_TYPELESS:
            return VK_FORMAT_R8G8_UNORM;
        case RenderFormat::R8G8_UNORM:
            return VK_FORMAT_R8G8_UNORM;
        case RenderFormat::R8G8_UINT:
            return VK_FORMAT_R8G8_UINT;
        case RenderFormat::R8G8_SNORM:
            return VK_FORMAT_R8G8_SNORM;
        case RenderFormat::R8G8_SINT:
            return VK_FORMAT_R8G8_SINT;
        case RenderFormat::R16_TYPELESS:
            return VK_FORMAT_R16_SFLOAT;
        case RenderFormat::R16_FLOAT:
            return VK_FORMAT_R16_SFLOAT;
        case RenderFormat::D16_UNORM:
            return VK_FORMAT_D16_UNORM;
        case RenderFormat::R16_UNORM:
            return VK_FORMAT_R16_UNORM;
        case RenderFormat::R16_UINT:
            return VK_FORMAT_R16_UINT;
        case RenderFormat::R16_SNORM:
            return VK_FORMAT_R16_SNORM;
        case RenderFormat::R16_SINT:
            return VK_FORMAT_R16_SINT;
        case RenderFormat::R8_TYPELESS:
            return VK_FORMAT_R8_UNORM;
        case RenderFormat::R8_UNORM:
            return VK_FORMAT_R8_UNORM;
        case RenderFormat::R8_UINT:
            return VK_FORMAT_R8_UINT;
        case RenderFormat::R8_SNORM:
            return VK_FORMAT_R8_SNORM;
        case RenderFormat::R8_SINT:
            return VK_FORMAT_R8_SINT;
        case RenderFormat::BC1_TYPELESS:
            return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        case RenderFormat::BC1_UNORM:
            return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        case RenderFormat::BC1_UNORM_SRGB:
            return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
        case RenderFormat::BC2_TYPELESS:
            return VK_FORMAT_BC2_UNORM_BLOCK;
        case RenderFormat::BC2_UNORM:
            return VK_FORMAT_BC2_UNORM_BLOCK;
        case RenderFormat::BC2_UNORM_SRGB:
            return VK_FORMAT_BC2_SRGB_BLOCK;
        case RenderFormat::BC3_TYPELESS:
            return VK_FORMAT_BC3_UNORM_BLOCK;
        case RenderFormat::BC3_UNORM:
            return VK_FORMAT_BC3_UNORM_BLOCK;
        case RenderFormat::BC3_UNORM_SRGB:
            return VK_FORMAT_BC3_SRGB_BLOCK;
        case RenderFormat::BC4_TYPELESS:
            return VK_FORMAT_BC4_UNORM_BLOCK;
        case RenderFormat::BC4_UNORM:
            return VK_FORMAT_BC4_UNORM_BLOCK;
        case RenderFormat::BC4_SNORM:
            return VK_FORMAT_BC4_SNORM_BLOCK;
        case RenderFormat::BC5_TYPELESS:
            return VK_FORMAT_BC5_UNORM_BLOCK;
        case RenderFormat::BC5_UNORM:
            return VK_FORMAT_BC5_UNORM_BLOCK;
        case RenderFormat::BC5_SNORM:
            return VK_FORMAT_BC5_SNORM_BLOCK;
        case RenderFormat::BC6H_TYPELESS:
            return VK_FORMAT_BC6H_UFLOAT_BLOCK;
        case RenderFormat::BC6H_UF16:
            return VK_FORMAT_BC6H_UFLOAT_BLOCK;
        case RenderFormat::BC6H_SF16:
            return VK_FORMAT_BC6H_SFLOAT_BLOCK;
        case RenderFormat::BC7_TYPELESS:
            return VK_FORMAT_BC7_UNORM_BLOCK;
        case RenderFormat::BC7_UNORM:
            return VK_FORMAT_BC7_UNORM_BLOCK;
        case RenderFormat::BC7_UNORM_SRGB:
            return VK_FORMAT_BC7_SRGB_BLOCK;
        case RenderFormat::ASTC_4X4_UNORM:
            return VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
        case RenderFormat::ASTC_4X4_UNORM_SRGB:
            return VK_FORMAT_ASTC_4x4_SRGB_BLOCK;
        case RenderFormat::ETC2_EAC_R11_UNORM:
            return VK_FORMAT_EAC_R11_UNORM_BLOCK;
        case RenderFormat::ETC2_EAC_R11G11_UNORM:
            return VK_FORMAT_EAC_R11G11_UNORM_BLOCK;
        case RenderFormat::R11G11B10_FLOAT:
            return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
        case RenderFormat::R10G10B10A2_UNORM:
            return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        default:
            assert(false && "Unknown format.");
            return VK_FORMAT_UNDEFINED;
        }
    }

    static RenderFormat fromVk(VkFormat format) {
        switch (format) {
        case VK_FORMAT_R32G32B32A32_SFLOAT:
            return RenderFormat::R32G32B32A32_FLOAT;
        case VK_FORMAT_R16G16B16A16_SFLOAT:
            return RenderFormat::R16G16B16A16_FLOAT;
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
            return RenderFormat::R11G11B10_FLOAT;
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
            return RenderFormat::R10G10B10A2_UNORM;
        case VK_FORMAT_R8G8B8A8_UNORM:
            return RenderFormat::R8G8B8A8_UNORM;
        case VK_FORMAT_R8G8B8A8_SRGB:
            return RenderFormat::R8G8B8A8_UNORM_SRGB;
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_SRGB:
            return RenderFormat::B8G8R8A8_UNORM;
        default:
            return RenderFormat::UNKNOWN;
        }
    }

    static VkImageType toImageType(RenderTextureDimension dimension) {
        switch (dimension) {
        case RenderTextureDimension::TEXTURE_1D:
            return VK_IMAGE_TYPE_1D;
        case RenderTextureDimension::TEXTURE_2D:
            return VK_IMAGE_TYPE_2D;
        case RenderTextureDimension::TEXTURE_3D:
            return VK_IMAGE_TYPE_3D;
        default:
            assert(false && "Unknown resource dimension.");
            return VK_IMAGE_TYPE_MAX_ENUM;
        }
    }

    static VkImageViewType toImageViewType(RenderTextureViewDimension dimension, uint16_t arraySize) {
        switch (dimension) {
        case RenderTextureViewDimension::TEXTURE_1D:
            return arraySize > 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D;
        case RenderTextureViewDimension::TEXTURE_2D:
            return arraySize > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        case RenderTextureViewDimension::TEXTURE_3D:
            return VK_IMAGE_VIEW_TYPE_3D;
        case RenderTextureViewDimension::TEXTURE_CUBE:
            return arraySize > 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE;
        default:
            assert(false && "Unknown resource dimension.");
            return VK_IMAGE_VIEW_TYPE_MAX_ENUM;
        }
    }

    static VkImageTiling toVk(RenderTextureArrangement arrangement) {
        switch (arrangement) {
        case RenderTextureArrangement::UNKNOWN:
            return VkImageTiling::VK_IMAGE_TILING_OPTIMAL;
        case RenderTextureArrangement::ROW_MAJOR:
            return VkImageTiling::VK_IMAGE_TILING_LINEAR;
        default:
            assert(false && "Unknown texture arrangement.");
            return VkImageTiling::VK_IMAGE_TILING_MAX_ENUM;
        }
    }

    static VkVertexInputRate toVk(RenderInputSlotClassification classification) {
        switch (classification) {
        case RenderInputSlotClassification::PER_VERTEX_DATA:
            return VK_VERTEX_INPUT_RATE_VERTEX;
        case RenderInputSlotClassification::PER_INSTANCE_DATA:
            return VK_VERTEX_INPUT_RATE_INSTANCE;
        default:
            assert(false && "Unknown input slot classification.");
            return VK_VERTEX_INPUT_RATE_MAX_ENUM;
        }
    }

    static VkCullModeFlags toVk(RenderCullMode cullMode) {
        switch (cullMode) {
        case RenderCullMode::NONE:
            return VK_CULL_MODE_NONE;
        case RenderCullMode::FRONT:
            return VK_CULL_MODE_FRONT_BIT;
        case RenderCullMode::BACK:
            return VK_CULL_MODE_BACK_BIT;
        default:
            assert(false && "Unknown cull mode.");
            return VK_CULL_MODE_FLAG_BITS_MAX_ENUM;
        }
    }

    // VK_POLYGON_MODE_LINE needs the fillModeNonSolid feature, which createDevice
    // enables wherever the physical device reports it.
    static VkPolygonMode toVk(RenderFillMode fillMode) {
        switch (fillMode) {
        case RenderFillMode::SOLID:
            return VK_POLYGON_MODE_FILL;
        case RenderFillMode::WIREFRAME:
            return VK_POLYGON_MODE_LINE;
        default:
            assert(false && "Unknown fill mode.");
            return VK_POLYGON_MODE_MAX_ENUM;
        }
    }

    static VkFrontFace toVk(RenderFrontFace frontFace) {
        switch (frontFace) {
        case RenderFrontFace::CLOCKWISE:
            return VK_FRONT_FACE_CLOCKWISE;
        case RenderFrontFace::COUNTER_CLOCKWISE:
            return VK_FRONT_FACE_COUNTER_CLOCKWISE;
        default:
            assert(false && "Unknown front face.");
            return VK_FRONT_FACE_CLOCKWISE;
        }
    }

    static VkPrimitiveTopology toVk(RenderPrimitiveTopology topology) {
        switch (topology) {
        case RenderPrimitiveTopology::POINT_LIST:
            return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        case RenderPrimitiveTopology::LINE_LIST:
            return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        case RenderPrimitiveTopology::LINE_STRIP:
            return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
        case RenderPrimitiveTopology::TRIANGLE_LIST:
            return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; 
        case RenderPrimitiveTopology::TRIANGLE_STRIP:
            return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;  
        case RenderPrimitiveTopology::TRIANGLE_FAN:
            return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
        default:
            assert(false && "Unknown primitive topology type.");
            return VK_PRIMITIVE_TOPOLOGY_MAX_ENUM;
        }
    }

    static VkBlendFactor toVk(RenderBlend blend) {
        switch (blend) {
        case RenderBlend::ZERO:
            return VK_BLEND_FACTOR_ZERO;
        case RenderBlend::ONE:
            return VK_BLEND_FACTOR_ONE;
        case RenderBlend::SRC_COLOR:
            return VK_BLEND_FACTOR_SRC_COLOR;
        case RenderBlend::INV_SRC_COLOR:
            return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case RenderBlend::SRC_ALPHA:
            return VK_BLEND_FACTOR_SRC_ALPHA;
        case RenderBlend::INV_SRC_ALPHA:
            return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case RenderBlend::DEST_ALPHA:
            return VK_BLEND_FACTOR_DST_ALPHA;
        case RenderBlend::INV_DEST_ALPHA:
            return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case RenderBlend::DEST_COLOR:
            return VK_BLEND_FACTOR_DST_COLOR;
        case RenderBlend::INV_DEST_COLOR:
            return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case RenderBlend::SRC_ALPHA_SAT:
            return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case RenderBlend::BLEND_FACTOR:
            return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case RenderBlend::INV_BLEND_FACTOR:
            return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        case RenderBlend::SRC1_COLOR:
            return VK_BLEND_FACTOR_SRC1_COLOR;
        case RenderBlend::INV_SRC1_COLOR:
            return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
        case RenderBlend::SRC1_ALPHA:
            return VK_BLEND_FACTOR_SRC1_ALPHA;
        case RenderBlend::INV_SRC1_ALPHA:
            return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
        default:
            assert(false && "Unknown blend factor.");
            return VK_BLEND_FACTOR_MAX_ENUM;
        }
    }

    static VkBlendOp toVk(RenderBlendOperation operation) {
        switch (operation) {
        case RenderBlendOperation::ADD:
            return VK_BLEND_OP_ADD;
        case RenderBlendOperation::SUBTRACT:
            return VK_BLEND_OP_SUBTRACT;
        case RenderBlendOperation::REV_SUBTRACT:
            return VK_BLEND_OP_REVERSE_SUBTRACT;
        case RenderBlendOperation::MIN:
            return VK_BLEND_OP_MIN;
        case RenderBlendOperation::MAX:
            return VK_BLEND_OP_MAX;
        default:
            assert(false && "Unknown blend operation.");
            return VK_BLEND_OP_MAX_ENUM;
        }
    }

    static VkLogicOp toVk(RenderLogicOperation operation) {
        switch (operation) {
        case RenderLogicOperation::CLEAR:
            return VK_LOGIC_OP_CLEAR;
        case RenderLogicOperation::SET:
            return VK_LOGIC_OP_SET;
        case RenderLogicOperation::COPY:
            return VK_LOGIC_OP_COPY;
        case RenderLogicOperation::COPY_INVERTED:
            return VK_LOGIC_OP_COPY_INVERTED;
        case RenderLogicOperation::NOOP:
            return VK_LOGIC_OP_NO_OP;
        case RenderLogicOperation::INVERT:
            return VK_LOGIC_OP_INVERT;
        case RenderLogicOperation::AND:
            return VK_LOGIC_OP_AND;
        case RenderLogicOperation::NAND:
            return VK_LOGIC_OP_NAND;
        case RenderLogicOperation::OR:
            return VK_LOGIC_OP_OR;
        case RenderLogicOperation::NOR:
            return VK_LOGIC_OP_NOR;
        case RenderLogicOperation::XOR:
            return VK_LOGIC_OP_XOR;
        case RenderLogicOperation::EQUIV:
            return VK_LOGIC_OP_EQUIVALENT;
        case RenderLogicOperation::AND_REVERSE:
            return VK_LOGIC_OP_AND_REVERSE;
        case RenderLogicOperation::AND_INVERTED:
            return VK_LOGIC_OP_AND_INVERTED;
        case RenderLogicOperation::OR_REVERSE:
            return VK_LOGIC_OP_OR_REVERSE;
        case RenderLogicOperation::OR_INVERTED:
            return VK_LOGIC_OP_OR_INVERTED;
        default:
            assert(false && "Unknown logic operation.");
            return VK_LOGIC_OP_MAX_ENUM;
        }
    }

    static VkCompareOp toVk(RenderComparisonFunction function) {
        switch (function) {
        case RenderComparisonFunction::NEVER:
            return VK_COMPARE_OP_NEVER;
        case RenderComparisonFunction::LESS:
            return VK_COMPARE_OP_LESS;
        case RenderComparisonFunction::EQUAL:
            return VK_COMPARE_OP_EQUAL;
        case RenderComparisonFunction::LESS_EQUAL:
            return VK_COMPARE_OP_LESS_OR_EQUAL;
        case RenderComparisonFunction::GREATER:
            return VK_COMPARE_OP_GREATER;
        case RenderComparisonFunction::NOT_EQUAL:
            return VK_COMPARE_OP_NOT_EQUAL;
        case RenderComparisonFunction::GREATER_EQUAL:
            return VK_COMPARE_OP_GREATER_OR_EQUAL;
        case RenderComparisonFunction::ALWAYS:
            return VK_COMPARE_OP_ALWAYS;
        default:
            assert(false && "Unknown comparison function.");
            return VK_COMPARE_OP_MAX_ENUM;
        }
    }

    static VkStencilOp toVk(RenderStencilOp operation) {
        switch (operation) {
        case RenderStencilOp::KEEP:
            return VK_STENCIL_OP_KEEP;
        case RenderStencilOp::ZERO:
            return VK_STENCIL_OP_ZERO;
        case RenderStencilOp::REPLACE:
            return VK_STENCIL_OP_REPLACE;
        case RenderStencilOp::INCREMENT_AND_CLAMP:
            return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
        case RenderStencilOp::DECREMENT_AND_CLAMP:
            return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
        case RenderStencilOp::INVERT:
            return VK_STENCIL_OP_INVERT;
        case RenderStencilOp::INCREMENT_AND_WRAP:
            return VK_STENCIL_OP_INCREMENT_AND_WRAP;
        case RenderStencilOp::DECREMENT_AND_WRAP:
            return VK_STENCIL_OP_DECREMENT_AND_WRAP;
        default:
            assert(false && "Unknown stencil operation.");
            return VK_STENCIL_OP_MAX_ENUM;
        }
    }

    static VkDescriptorType toVk(RenderDescriptorRangeType type) {
        switch (type) {
        case RenderDescriptorRangeType::CONSTANT_BUFFER:
            return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        case RenderDescriptorRangeType::FORMATTED_BUFFER:
            return VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
        case RenderDescriptorRangeType::READ_WRITE_FORMATTED_BUFFER:
            return VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
        case RenderDescriptorRangeType::TEXTURE:
            return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        case RenderDescriptorRangeType::READ_WRITE_TEXTURE:
            return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        case RenderDescriptorRangeType::SAMPLER:
            return VK_DESCRIPTOR_TYPE_SAMPLER;
        case RenderDescriptorRangeType::STRUCTURED_BUFFER:
            return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        case RenderDescriptorRangeType::READ_WRITE_STRUCTURED_BUFFER:
            return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        case RenderDescriptorRangeType::BYTE_ADDRESS_BUFFER:
            return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        case RenderDescriptorRangeType::READ_WRITE_BYTE_ADDRESS_BUFFER:
            return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        case RenderDescriptorRangeType::STORAGE_BUFFER_DYNAMIC:
            return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
        case RenderDescriptorRangeType::ACCELERATION_STRUCTURE:
            return VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
        default:
            assert(false && "Unknown descriptor range type.");
            return VK_DESCRIPTOR_TYPE_MAX_ENUM;
        }
    }

    static VkFilter toVk(RenderFilter filter) {
        switch (filter) {
        case RenderFilter::NEAREST:
            return VK_FILTER_NEAREST;
        case RenderFilter::LINEAR:
            return VK_FILTER_LINEAR;
        default:
            assert(false && "Unknown filter.");
            return VK_FILTER_MAX_ENUM;
        }
    }

    static VkSamplerMipmapMode toVk(RenderMipmapMode mode) {
        switch (mode) {
        case RenderMipmapMode::NEAREST:
            return VK_SAMPLER_MIPMAP_MODE_NEAREST;
        case RenderMipmapMode::LINEAR:
            return VK_SAMPLER_MIPMAP_MODE_LINEAR;
        default:
            assert(false && "Unknown mipmap mode.");
            return VK_SAMPLER_MIPMAP_MODE_MAX_ENUM;
        }
    }

    static VkSamplerAddressMode toVk(RenderTextureAddressMode mode, bool samplerMirrorClampToEdgeSupported) {
        switch (mode) {
        case RenderTextureAddressMode::WRAP:
            return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case RenderTextureAddressMode::MIRROR:
            return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case RenderTextureAddressMode::CLAMP:
            return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case RenderTextureAddressMode::BORDER:
            return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        case RenderTextureAddressMode::MIRROR_ONCE:
            assert(samplerMirrorClampToEdgeSupported && "MIRROR_ONCE is not supported when samplerMirrorClampToEdge is not supported.");
            return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
        default:
            assert(false && "Unknown texture address mode.");
            return VK_SAMPLER_ADDRESS_MODE_MAX_ENUM;
        }
    }

    static VkBorderColor toVk(RenderBorderColor color) {
        switch (color) {
        case RenderBorderColor::TRANSPARENT_BLACK:
            return VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        case RenderBorderColor::OPAQUE_BLACK:
            return VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        case RenderBorderColor::OPAQUE_WHITE:
            return VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        default:
            assert(false && "Unknown border color.");
            return VK_BORDER_COLOR_MAX_ENUM;
        }
    }

    static VkAccelerationStructureTypeKHR toVk(RenderAccelerationStructureType type) {
        switch (type) {
        case RenderAccelerationStructureType::TOP_LEVEL:
            return VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        case RenderAccelerationStructureType::BOTTOM_LEVEL:
            return VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        default:
            assert(false && "Unknown acceleration structure type.");
            return VK_ACCELERATION_STRUCTURE_TYPE_MAX_ENUM_KHR;
        }
    }
    
    static VkPipelineStageFlags toStageFlags(RenderBarrierStages stages, bool geometrySupported, bool rtSupported) {
        VkPipelineStageFlags flags = 0;

        if (stages & RenderBarrierStage::GRAPHICS) {
            flags |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
            flags |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
            flags |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
            flags |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            flags |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
            flags |= VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
            flags |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;

            if (geometrySupported) {
                flags |= VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT;
            }
        }

        if (stages & RenderBarrierStage::COMPUTE) {
            flags |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;

            if (rtSupported) {
                flags |= VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
                flags |= VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR;
            }
        }

        if (stages & RenderBarrierStage::COPY) {
            flags |= VK_PIPELINE_STAGE_TRANSFER_BIT;
            flags |= VK_PIPELINE_STAGE_HOST_BIT;
        }

        return flags;
    }

    static VkShaderStageFlagBits toStage(RenderRaytracingPipelineLibrarySymbolType type) {
        switch (type) {
        case RenderRaytracingPipelineLibrarySymbolType::RAYGEN:
            return VK_SHADER_STAGE_RAYGEN_BIT_KHR;
        case RenderRaytracingPipelineLibrarySymbolType::MISS:
            return VK_SHADER_STAGE_MISS_BIT_KHR;
        case RenderRaytracingPipelineLibrarySymbolType::CLOSEST_HIT:
            return VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR;
        case RenderRaytracingPipelineLibrarySymbolType::ANY_HIT:
            return VK_SHADER_STAGE_ANY_HIT_BIT_KHR;
        case RenderRaytracingPipelineLibrarySymbolType::INTERSECTION:
            return VK_SHADER_STAGE_INTERSECTION_BIT_KHR;
        case RenderRaytracingPipelineLibrarySymbolType::CALLABLE:
            return VK_SHADER_STAGE_CALLABLE_BIT_KHR;
        default:
            assert(false && "Unknown raytracing pipeline library symbol type.");
            return VkShaderStageFlagBits(0);
        }
    }

    static uint32_t toFamilyIndex(RenderCommandListType type) {
        switch (type) {
        case RenderCommandListType::DIRECT:
            return 0;
        case RenderCommandListType::COMPUTE:
            return 1;
        case RenderCommandListType::COPY:
            return 2;
        default:
            assert(false && "Unknown command list type.");
            return 0;
        }
    }

    static VkIndexType toIndexType(RenderFormat format) {
        switch (format) {
        case RenderFormat::R8_UINT:
            return VK_INDEX_TYPE_UINT8_EXT;
        case RenderFormat::R16_UINT:
            return VK_INDEX_TYPE_UINT16;
        case RenderFormat::R32_UINT:
            return VK_INDEX_TYPE_UINT32;
        default:
            assert(false && "Format is not supported as an index type.");
            return VK_INDEX_TYPE_MAX_ENUM;
        }
    }

    static VkBuildAccelerationStructureFlagsKHR toRTASBuildFlags(bool preferFastBuild, bool preferFastTrace) {
        VkBuildAccelerationStructureFlagsKHR flags = 0;
        flags |= preferFastBuild ? VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR : 0;
        flags |= preferFastTrace ? VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR : 0;
        return flags;
    }
    
    static VkImageLayout toImageLayout(RenderTextureLayout layout) {
        switch (layout) {
        case RenderTextureLayout::UNKNOWN:
            return VK_IMAGE_LAYOUT_UNDEFINED;
        case RenderTextureLayout::GENERAL:
            return VK_IMAGE_LAYOUT_GENERAL;
        case RenderTextureLayout::SHADER_READ:
            return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        case RenderTextureLayout::COLOR_WRITE:
            return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        case RenderTextureLayout::DEPTH_WRITE:
            return VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        case RenderTextureLayout::DEPTH_READ:
            return VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        case RenderTextureLayout::COPY_SOURCE:
            return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        case RenderTextureLayout::COPY_DEST:
            return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        case RenderTextureLayout::RESOLVE_SOURCE:
            return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        case RenderTextureLayout::RESOLVE_DEST:
            return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        case RenderTextureLayout::PRESENT:
            return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        default:
            assert(false && "Unknown texture layout.");
            return VK_IMAGE_LAYOUT_UNDEFINED;
        }
    }

    static VkImageAspectFlags toViewAspectFlags(const RenderTextureFlags flags) {
        return (flags & RenderTextureFlag::DEPTH_TARGET) != 0 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    }

    static VkImageAspectFlags toAspectFlags(const RenderFormat format, const RenderTextureFlags flags) {
        VkImageAspectFlags aspect = toViewAspectFlags(flags);
        if ((flags & RenderTextureFlag::DEPTH_TARGET) != 0 && RenderFormatIsStencil(format)) {
            aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
        }
        return aspect;
    }

    static VkComponentSwizzle toVk(RenderSwizzle swizzle) {
        switch (swizzle) {
        case RenderSwizzle::IDENTITY:
            return VK_COMPONENT_SWIZZLE_IDENTITY;
        case RenderSwizzle::ZERO:
            return VK_COMPONENT_SWIZZLE_ZERO;
        case RenderSwizzle::ONE:
            return VK_COMPONENT_SWIZZLE_ONE;
        case RenderSwizzle::R:
            return VK_COMPONENT_SWIZZLE_R;
        case RenderSwizzle::G:
            return VK_COMPONENT_SWIZZLE_G;
        case RenderSwizzle::B:
            return VK_COMPONENT_SWIZZLE_B;
        case RenderSwizzle::A:
            return VK_COMPONENT_SWIZZLE_A;
        default:
            assert(false && "Unknown swizzle type.");
            return VK_COMPONENT_SWIZZLE_IDENTITY;
        }
    }

    static RenderDeviceType toDeviceType(VkPhysicalDeviceType type) {
        switch (type) {
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
            return RenderDeviceType::INTEGRATED;
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
            return RenderDeviceType::DISCRETE;
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
            return RenderDeviceType::VIRTUAL;
        case VK_PHYSICAL_DEVICE_TYPE_CPU:
            return RenderDeviceType::CPU;
        default:
            return RenderDeviceType::UNKNOWN;
        }
    }

    static void setObjectName(VkDevice device, VkObjectType objectType, uint64_t object, const std::string &name) {
#   ifdef VULKAN_OBJECT_NAMES_ENABLED
        if (vkSetDebugUtilsObjectNameEXT == nullptr) {
            return;
        }
        VkDebugUtilsObjectNameInfoEXT nameInfo = {};
        nameInfo.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT;
        nameInfo.objectType = objectType;
        nameInfo.objectHandle = object;
        nameInfo.pObjectName = name.c_str();
        VkResult res = vkSetDebugUtilsObjectNameEXT(device, &nameInfo);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkSetDebugUtilsObjectNameEXT failed with error code 0x%X.", res);
            return;
        }
#   endif
    }

    static VkDeviceAddress getBufferDeviceAddressVk(VkDevice device, const VkBufferDeviceAddressInfo *info) {
        if (vkGetBufferDeviceAddress != nullptr) {
            return vkGetBufferDeviceAddress(device, info);
        }
        if (vkGetBufferDeviceAddressKHR != nullptr) {
            return vkGetBufferDeviceAddressKHR(device, info);
        }
        return 0;
    }

    static void fillSpecInfo(const RenderSpecConstant *specConstants, uint32_t specConstantsCount,
        VkSpecializationInfo &specInfo, VkSpecializationMapEntry *specEntries, uint32_t *specData)
    {
        for (uint32_t i = 0; i < specConstantsCount; i++) {
            VkSpecializationMapEntry &entry = specEntries[i];
            entry.constantID = specConstants[i].index;
            entry.offset = i * sizeof(uint32_t);
            entry.size = sizeof(uint32_t);
            specData[i] = specConstants[i].value;
        }

        specInfo.mapEntryCount = specConstantsCount;
        specInfo.pMapEntries = specEntries;
        specInfo.dataSize = specConstantsCount * sizeof(uint32_t);
        specInfo.pData = specData;
    }

    // Underlying implementation for popcount
    // https://stackoverflow.com/questions/109023/how-to-count-the-number-of-set-bits-in-a-32-bit-integer
    static int numberOfSetBits(uint32_t i) {
        i = i - ((i >> 1) & 0x55555555);
        i = (i & 0x33333333) + ((i >> 2) & 0x33333333);
        return (((i + (i >> 4)) & 0x0F0F0F0F) * 0x01010101) >> 24;
    }

    // VulkanBuffer

    VulkanBuffer::VulkanBuffer(VulkanDevice *device, VulkanPool *pool, const RenderBufferDesc &desc) {
        assert(device != nullptr);

        this->device = device;
        this->pool = pool;
        this->desc = desc;

        const RenderBufferFlags storageFormattedMask = (RenderBufferFlag::STORAGE | RenderBufferFlag::FORMATTED);
        VkBufferCreateInfo bufferInfo = {};
        bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferInfo.size = desc.size;
        bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        bufferInfo.usage |= (desc.flags & RenderBufferFlag::VERTEX) ? VK_BUFFER_USAGE_VERTEX_BUFFER_BIT : 0;
        bufferInfo.usage |= (desc.flags & RenderBufferFlag::INDEX) ? VK_BUFFER_USAGE_INDEX_BUFFER_BIT : 0;
        bufferInfo.usage |= (desc.flags & RenderBufferFlag::STORAGE) ? VK_BUFFER_USAGE_STORAGE_BUFFER_BIT : 0;
        bufferInfo.usage |= (desc.flags & RenderBufferFlag::CONSTANT) ? VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT : 0;
        bufferInfo.usage |= (desc.flags & RenderBufferFlag::FORMATTED) ? VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT : 0;
        bufferInfo.usage |= ((desc.flags & storageFormattedMask) == storageFormattedMask) ? VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT : 0;
        bufferInfo.usage |= (desc.flags & RenderBufferFlag::ACCELERATION_STRUCTURE) ? VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR : 0;
        bufferInfo.usage |= (desc.flags & RenderBufferFlag::ACCELERATION_STRUCTURE_SCRATCH) ? VK_BUFFER_USAGE_STORAGE_BUFFER_BIT : 0;
        bufferInfo.usage |= (desc.flags & RenderBufferFlag::ACCELERATION_STRUCTURE_INPUT) ? VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR : 0;
        bufferInfo.usage |= (desc.flags & RenderBufferFlag::SHADER_BINDING_TABLE) ? VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR : 0;
        
        const uint32_t deviceAddressMask = RenderBufferFlag::CONSTANT | RenderBufferFlag::ACCELERATION_STRUCTURE | RenderBufferFlag::ACCELERATION_STRUCTURE_SCRATCH | RenderBufferFlag::ACCELERATION_STRUCTURE_INPUT | RenderBufferFlag::SHADER_BINDING_TABLE;
        const bool useDeviceAddress = device->capabilities.bufferDeviceAddress && (desc.flags & deviceAddressMask);
        bufferInfo.usage |= useDeviceAddress ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0;
        
        VmaAllocationCreateInfo createInfo = {};
        /* TODO: Debug pools.
        createInfo.pool = (pool != nullptr) ? pool->vk : VK_NULL_HANDLE;
        */
        createInfo.usage = VMA_MEMORY_USAGE_AUTO;

        switch (desc.heapType) {
        case RenderHeapType::DEFAULT:
            bufferInfo.usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
            bufferInfo.usage |= VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            createInfo.preferredFlags |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
            break;
        case RenderHeapType::UPLOAD:
            bufferInfo.usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
            createInfo.flags |= VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
            break;
        case RenderHeapType::READBACK:
            bufferInfo.usage |= VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            createInfo.flags |= VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
            break;
        case RenderHeapType::GPU_UPLOAD:
            bufferInfo.usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
            bufferInfo.usage |= VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            createInfo.flags |= VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
            createInfo.requiredFlags |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
            break;
        default:
            assert(false && "Unknown heap type.");
            break;
        }

        if (desc.committed) {
            createInfo.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        }

        VkDeviceSize minAlignment = 0;

        // The specification imposes an alignment requirement for SBTs.
        if (desc.flags & RenderBufferFlag::SHADER_BINDING_TABLE) {
            minAlignment = device->rtPipelineProperties.shaderGroupBaseAlignment;
        }

        VkResult res;
        if (minAlignment > 0) {
            res = vmaCreateBufferWithAlignment(device->allocator, &bufferInfo, &createInfo, minAlignment, &vk, &allocation, &allocationInfo);
        }
        else {
            res = vmaCreateBuffer(device->allocator, &bufferInfo, &createInfo, &vk, &allocation, &allocationInfo);
        }

        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vmaCreateBuffer failed with error code 0x%X.", res);
            return;
        }
        VkMemoryPropertyFlags memoryProperties = 0;
        vmaGetMemoryTypeProperties(device->allocator, allocationInfo.memoryType, &memoryProperties);
        hostCoherent = (memoryProperties & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    }

    VulkanBuffer::~VulkanBuffer() {
        if (vk != VK_NULL_HANDLE) {
            vmaDestroyBuffer(device->allocator, vk, allocation);
        }
    }

    void *VulkanBuffer::map(uint32_t subresource, const RenderRange *readRange) {
        void *data = nullptr;
        VkResult res = vmaMapMemory(device->allocator, allocation, &data);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vmaMapMemory failed with error code 0x%X.", res);
            return nullptr;
        }
        // WoS port: readback buffers can land in cached, non-coherent memory. Invalidate before
        // the CPU reads data written by the GPU; coherent drivers skip this with zero cost.
        if (!hostCoherent && desc.heapType == RenderHeapType::READBACK) {
            const uint64_t begin = readRange ? readRange->begin : 0;
            const uint64_t end = readRange ? readRange->end : desc.size;
            invalidateMappedRange(begin, end > begin ? end - begin : 0);
        }

        return data;
    }

    void VulkanBuffer::unmap(uint32_t subresource, const RenderRange *writtenRange) {
        if (!hostCoherent) {
            if (writtenRange != nullptr) {
                if (writtenRange->end > writtenRange->begin)
                    flushMappedRange(writtenRange->begin, writtenRange->end - writtenRange->begin);
            } else if (desc.heapType == RenderHeapType::UPLOAD ||
                       desc.heapType == RenderHeapType::GPU_UPLOAD) {
                flushMappedRange(0, desc.size);
            }
        }
        vmaUnmapMemory(device->allocator, allocation);
    }

    void VulkanBuffer::flushMappedRange(uint64_t offset, uint64_t size) {
        if (hostCoherent || allocation == VK_NULL_HANDLE || size == 0 || offset >= desc.size)
            return;
        if (size > desc.size - offset)
            size = desc.size - offset;
        vmaFlushAllocation(device->allocator, allocation, offset, size);
    }

    void VulkanBuffer::invalidateMappedRange(uint64_t offset, uint64_t size) {
        if (hostCoherent || allocation == VK_NULL_HANDLE || size == 0 || offset >= desc.size)
            return;
        if (size > desc.size - offset)
            size = desc.size - offset;
        vmaInvalidateAllocation(device->allocator, allocation, offset, size);
    }

    std::unique_ptr<RenderBufferFormattedView> VulkanBuffer::createBufferFormattedView(RenderFormat format) {
        return std::make_unique<VulkanBufferFormattedView>(this, format);
    }

    void VulkanBuffer::setName(const std::string &name) {
        setObjectName(device->vk, VK_OBJECT_TYPE_BUFFER, uint64_t(vk), name);
    }

    uint64_t VulkanBuffer::getDeviceAddress() const {
        assert((desc.flags & RenderBufferFlag::DEVICE_ADDRESSABLE) != 0 && "Buffer must have been created with GPU_ADDRESSABLE flag.");
        if (!device->capabilities.bufferDeviceAddress ||
            (vkGetBufferDeviceAddress == nullptr && vkGetBufferDeviceAddressKHR == nullptr)) {
            return 0;
        }
        VkBufferDeviceAddressInfo info;
        info.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        info.pNext = nullptr;
        info.buffer = vk;
        return getBufferDeviceAddressVk(device->vk, &info);
    }

    // VulkanBufferFormattedView

    VulkanBufferFormattedView::VulkanBufferFormattedView(VulkanBuffer *buffer, RenderFormat format) {
        assert(buffer != nullptr);
        assert((buffer->desc.flags & RenderBufferFlag::FORMATTED) && "Buffer must allow formatted views.");

        this->buffer = buffer;

        VkBufferViewCreateInfo createInfo = {};
        createInfo.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO;
        createInfo.buffer = buffer->vk;
        createInfo.format = toVk(format);
        createInfo.offset = 0;
        createInfo.range = buffer->desc.size;

        VkResult res = vkCreateBufferView(buffer->device->vk, &createInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkCreateBufferView failed with error code 0x%X.", res);
            return;
        }
    }

    VulkanBufferFormattedView::~VulkanBufferFormattedView() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroyBufferView(buffer->device->vk, vk, nullptr);
        }
    }

    // VulkanTexture

    VulkanTexture::VulkanTexture(VulkanDevice *device, VulkanPool *pool, const RenderTextureDesc &desc) {
        assert(device != nullptr);

        this->device = device;
        this->pool = pool;
        this->desc = desc;
        this->ownership = true;

        VkImageCreateInfo imageInfo = {};
        imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.imageType = toImageType(desc.dimension);
        imageInfo.format = toVk(desc.format);
        imageInfo.extent.width = uint32_t(desc.width);
        imageInfo.extent.height = desc.height;
        imageInfo.extent.depth = desc.depth;
        imageInfo.mipLevels = desc.mipLevels;
        imageInfo.arrayLayers = desc.arraySize;
        imageInfo.samples = VkSampleCountFlagBits(desc.multisampling.sampleCount);
        imageInfo.tiling = toVk(desc.textureArrangement);
        imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        imageInfo.usage |= (desc.flags & RenderTextureFlag::RENDER_TARGET) ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0;
        imageInfo.usage |= (desc.flags & RenderTextureFlag::DEPTH_TARGET) ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : 0;
        imageInfo.usage |= (desc.flags & RenderTextureFlag::STORAGE) ? VK_IMAGE_USAGE_STORAGE_BIT : 0;

        if (desc.multisampling.sampleLocationsEnabled && (desc.flags & RenderTextureFlag::DEPTH_TARGET)) {
            imageInfo.flags |= VK_IMAGE_CREATE_SAMPLE_LOCATIONS_COMPATIBLE_DEPTH_BIT_EXT;
        }

        if (desc.flags & RenderTextureFlag::CUBE) {
            imageInfo.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        }

        imageFormat = imageInfo.format;
        fillSubresourceRange();

        VmaAllocationCreateInfo createInfo = {};
        createInfo.pool = (pool != nullptr) ? pool->vk : VK_NULL_HANDLE;
        createInfo.preferredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

        if (desc.committed) {
            createInfo.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        }

        VkResult res = vmaCreateImage(device->allocator, &imageInfo, &createInfo, &vk, &allocation, &allocationInfo);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vmaCreateImage failed with error code 0x%X.", res);
            return;
        }

        createImageView(imageInfo.format);
    }

    VulkanTexture::VulkanTexture(VulkanDevice *device, VkImage image) {
        assert(device != nullptr);
        assert(image != VK_NULL_HANDLE);

        this->device = device;
        vk = image;
    }

    VulkanTexture::~VulkanTexture() {
        if (imageView != VK_NULL_HANDLE) {
            VkCallScope vk_scope("vkDestroyImageView(tex)");
            vkDestroyImageView(device->vk, imageView, nullptr);
        }

        if (ownership && (vk != VK_NULL_HANDLE)) {
            VkCallScope vk_scope("vmaDestroyImage");
            vmaDestroyImage(device->allocator, vk, allocation);
        }
    }
    
    void VulkanTexture::createImageView(VkFormat format) {
        VkImageView view = VK_NULL_HANDLE;
        VkImageViewCreateInfo viewInfo = {};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = vk;
        viewInfo.viewType = toImageViewType(RenderTextureDimensionToView(desc.dimension), desc.arraySize);
        viewInfo.format = format;
        viewInfo.components.r = VK_COMPONENT_SWIZZLE_IDENTITY;
        viewInfo.components.g = VK_COMPONENT_SWIZZLE_IDENTITY;
        viewInfo.components.b = VK_COMPONENT_SWIZZLE_IDENTITY;
        viewInfo.components.a = VK_COMPONENT_SWIZZLE_IDENTITY;
        viewInfo.subresourceRange = imageSubresourceRange;
        
        VkResult res;
        {
            VkCallScope vk_scope("vkCreateImageView(tex)");
            res = vkCreateImageView(device->vk, &viewInfo, nullptr, &imageView);
        }
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkCreateImageView failed with error code 0x%X.", res);
            return;
        }
    }

    std::unique_ptr<RenderTextureView> VulkanTexture::createTextureView(const RenderTextureViewDesc &desc) const {
        return std::make_unique<VulkanTextureView>(this, desc);
    }

    void VulkanTexture::setName(const std::string &name) {
        setObjectName(device->vk, VK_OBJECT_TYPE_IMAGE, uint64_t(vk), name);
    }

    void VulkanTexture::fillSubresourceRange() {
        imageSubresourceRange.aspectMask = toViewAspectFlags(desc.flags);
        imageSubresourceRange.baseMipLevel = 0;
        imageSubresourceRange.levelCount = desc.mipLevels;
        imageSubresourceRange.baseArrayLayer = 0;
        imageSubresourceRange.layerCount = desc.arraySize;
    }

    // VulkanTextureView

    VulkanTextureView::VulkanTextureView(const VulkanTexture *texture, const RenderTextureViewDesc &desc) {
        assert(texture != nullptr);
        assert(desc.mipSlice < texture->desc.mipLevels);
        assert(desc.arrayIndex < texture->desc.arraySize);

        this->texture = texture;
        this->desc = desc;

        const uint32_t mipLevels = std::min(desc.mipLevels, texture->desc.mipLevels - desc.mipSlice);
        const uint32_t arraySize = std::min(desc.arraySize, texture->desc.arraySize - desc.arrayIndex);

        VkImageViewCreateInfo viewInfo = {};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = texture->vk;
        viewInfo.viewType = toImageViewType(desc.dimension, arraySize);
        viewInfo.format = toVk(desc.format);
        viewInfo.components.r = toVk(desc.componentMapping.r);
        viewInfo.components.g = toVk(desc.componentMapping.g);
        viewInfo.components.b = toVk(desc.componentMapping.b);
        viewInfo.components.a = toVk(desc.componentMapping.a);
        viewInfo.subresourceRange.aspectMask = toViewAspectFlags(texture->desc.flags);
        viewInfo.subresourceRange.baseMipLevel = desc.mipSlice;
        viewInfo.subresourceRange.levelCount = mipLevels;
        viewInfo.subresourceRange.baseArrayLayer = desc.arrayIndex;
        viewInfo.subresourceRange.layerCount = arraySize;

        VkResult res;
        {
            VkCallScope vk_scope("vkCreateImageView");
            res = vkCreateImageView(texture->device->vk, &viewInfo, nullptr, &vk);
        }
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkCreateImageView failed with error code 0x%X.", res);
            return;
        }
    }

    VulkanTextureView::~VulkanTextureView() {
        if (vk != VK_NULL_HANDLE) {
            VkCallScope vk_scope("vkDestroyImageView");
            vkDestroyImageView(texture->device->vk, vk, nullptr);
        }
    }

    // VulkanAccelerationStructure

    VulkanAccelerationStructure::VulkanAccelerationStructure(VulkanDevice *device, const RenderAccelerationStructureDesc &desc) {
        assert(device != nullptr);
        assert(desc.buffer.ref != nullptr);

        this->device = device;
        this->type = desc.type;

        const VulkanBuffer *interfaceBuffer = static_cast<const VulkanBuffer *>(desc.buffer.ref);
        VkAccelerationStructureCreateInfoKHR createInfo = {};
        createInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
        createInfo.buffer = interfaceBuffer->vk;
        createInfo.offset = desc.buffer.offset;
        createInfo.size = desc.size;
        createInfo.type = toVk(desc.type);

        VkResult res = vkCreateAccelerationStructureKHR(device->vk, &createInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkCreateAccelerationStructureKHR failed with error code 0x%X.", res);
            return;
        }
    }

    VulkanAccelerationStructure::~VulkanAccelerationStructure() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroyAccelerationStructureKHR(device->vk, vk, nullptr);
        }
    }

    // VulkanDescriptorSetLayout

    VulkanDescriptorSetLayout::VulkanDescriptorSetLayout(VulkanDevice *device, const RenderDescriptorSetDesc &descriptorSetDesc) {
        assert(device != nullptr);

        this->device = device;

        // Gather immutable sampler handles.
        thread_local std::vector<VkSampler> samplerHandles;
        samplerHandles.clear();

        for (uint32_t i = 0; i < descriptorSetDesc.descriptorRangesCount; i++) {
            const RenderDescriptorRange &srcRange = descriptorSetDesc.descriptorRanges[i];
            if (srcRange.immutableSampler != nullptr) {
                for (uint32_t j = 0; j < srcRange.count; j++) {
                    const VulkanSampler *interfaceSampler = static_cast<const VulkanSampler *>(srcRange.immutableSampler[j]);
                    assert(interfaceSampler != nullptr);
                    samplerHandles.emplace_back(interfaceSampler->vk);
                }
            }
        }
        
        // Create bindings.
        uint32_t immutableSamplerIndex = 0;
        for (uint32_t i = 0; i < descriptorSetDesc.descriptorRangesCount; i++) {
            const RenderDescriptorRange &srcRange = descriptorSetDesc.descriptorRanges[i];
            VkDescriptorSetLayoutBinding dstBinding = {};
            dstBinding.binding = srcRange.binding;
            dstBinding.descriptorCount = srcRange.count;
            dstBinding.stageFlags = VK_SHADER_STAGE_ALL;
            dstBinding.descriptorType = toVk(srcRange.type);
            if (srcRange.immutableSampler != nullptr) {
                dstBinding.pImmutableSamplers = &samplerHandles[immutableSamplerIndex];
                immutableSamplerIndex += srcRange.count;
            }

            uint32_t indexBase = uint32_t(descriptorIndexBases.size());
            uint32_t bindingIndex = uint32_t(setBindings.size());
            for (uint32_t j = 0; j < srcRange.count; j++) {
                descriptorIndexBases.emplace_back(indexBase);
                descriptorBindingIndices.emplace_back(bindingIndex);
            }

            setBindings.emplace_back(dstBinding);
        }

        VkDescriptorSetLayoutCreateInfo setLayoutInfo = {};
        setLayoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        setLayoutInfo.pBindings = !setBindings.empty() ? setBindings.data() : nullptr;
        setLayoutInfo.bindingCount = uint32_t(setBindings.size());
        
        thread_local std::vector<VkDescriptorBindingFlags> bindingFlags;
        VkDescriptorSetLayoutBindingFlagsCreateInfo flagsInfo = {};
        bool allSamplers = (descriptorSetDesc.descriptorRangesCount > 0);
        for (uint32_t i = 0; i < descriptorSetDesc.descriptorRangesCount; i++) {
            if (descriptorSetDesc.descriptorRanges[i].type != RenderDescriptorRangeType::SAMPLER) {
                allSamplers = false;
                break;
            }
        }
        const bool useUpdateAfterBind = allSamplers
            ? device->samplerUpdateAfterBindSupported
            : device->descriptorSampledImageUpdateAfterBindSupported;
        const bool useBindingFlags =
            device->descriptorIndexingSupported && descriptorSetDesc.lastRangeIsBoundless &&
            (descriptorSetDesc.descriptorRangesCount > 0);
        if (useBindingFlags) {
            bindingFlags.clear();
            bindingFlags.resize(descriptorSetDesc.descriptorRangesCount, 0);
            const VkDescriptorBindingFlags updateAfterBindFlag =
                useUpdateAfterBind ? VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT : 0;
            bindingFlags[descriptorSetDesc.descriptorRangesCount - 1] =
                updateAfterBindFlag | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
                VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT;

            flagsInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
            flagsInfo.pBindingFlags = bindingFlags.data();
            flagsInfo.bindingCount = uint32_t(bindingFlags.size());

            setLayoutInfo.pNext = &flagsInfo;
            if (useUpdateAfterBind) {
                setLayoutInfo.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
            }
        }
        
        VkResult res = vkCreateDescriptorSetLayout(device->vk, &setLayoutInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic(
                "vkCreateDescriptorSetLayout failed: res=0x%X bindings=%u bindingFlags=%d uab=%d "
                "firstCount=%u firstType=%u",
                res, uint32_t(setBindings.size()), useBindingFlags ? 1 : 0,
                useUpdateAfterBind ? 1 : 0,
                setBindings.empty() ? 0u : setBindings[0].descriptorCount,
                setBindings.empty() ? 0u : uint32_t(setBindings[0].descriptorType));
            logVulkanDiagnostic("vkCreateDescriptorSetLayout failed with error code 0x%X.", res);
            return;
        }
    }

    VulkanDescriptorSetLayout::~VulkanDescriptorSetLayout() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroyDescriptorSetLayout(device->vk, vk, nullptr);
        }
    }

    // VulkanPipelineLayout

    VulkanPipelineLayout::VulkanPipelineLayout(VulkanDevice *device, const RenderPipelineLayoutDesc &desc) {
        assert(device != nullptr);

        this->device = device;

        VkPipelineLayoutCreateInfo layoutInfo = {};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;

        for (uint32_t i = 0; i < desc.pushConstantRangesCount; i++) {
            const RenderPushConstantRange &srcRange = desc.pushConstantRanges[i];
            VkPushConstantRange dstRange = {};
            dstRange.size = srcRange.size;
            dstRange.offset = srcRange.offset;
            dstRange.stageFlags |= (srcRange.stageFlags & RenderShaderStageFlag::VERTEX) ? VK_SHADER_STAGE_VERTEX_BIT : 0;
            dstRange.stageFlags |= (srcRange.stageFlags & RenderShaderStageFlag::GEOMETRY) ? VK_SHADER_STAGE_GEOMETRY_BIT : 0;
            dstRange.stageFlags |= (srcRange.stageFlags & RenderShaderStageFlag::PIXEL) ? VK_SHADER_STAGE_FRAGMENT_BIT : 0;
            dstRange.stageFlags |= (srcRange.stageFlags & RenderShaderStageFlag::COMPUTE) ? VK_SHADER_STAGE_COMPUTE_BIT : 0;
            dstRange.stageFlags |= (srcRange.stageFlags & RenderShaderStageFlag::RAYGEN) ? VK_SHADER_STAGE_RAYGEN_BIT_KHR : 0;
            dstRange.stageFlags |= (srcRange.stageFlags & RenderShaderStageFlag::ANY_HIT) ? VK_SHADER_STAGE_ANY_HIT_BIT_KHR : 0;
            dstRange.stageFlags |= (srcRange.stageFlags & RenderShaderStageFlag::CLOSEST_HIT) ? VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR : 0;
            dstRange.stageFlags |= (srcRange.stageFlags & RenderShaderStageFlag::MISS) ? VK_SHADER_STAGE_MISS_BIT_KHR : 0;
            dstRange.stageFlags |= (srcRange.stageFlags & RenderShaderStageFlag::CALLABLE) ? VK_SHADER_STAGE_CALLABLE_BIT_KHR : 0;
            pushConstantRanges.emplace_back(dstRange);
        }

        layoutInfo.pPushConstantRanges = !pushConstantRanges.empty() ? pushConstantRanges.data() : nullptr;
        layoutInfo.pushConstantRangeCount = uint32_t(pushConstantRanges.size());

        thread_local std::vector<VkDescriptorSetLayout> setLayoutHandles;
        setLayoutHandles.clear();

        for (uint32_t i = 0; i < desc.descriptorSetDescsCount; i++) {
            VulkanDescriptorSetLayout *setLayout = new VulkanDescriptorSetLayout(device, desc.descriptorSetDescs[i]);
            descriptorSetLayouts.emplace_back(setLayout);
            if (setLayout->vk == VK_NULL_HANDLE) {
                logVulkanDiagnostic(
                    "vkCreatePipelineLayout aborted: set %u layout is VK_NULL_HANDLE (sets=%u maxSets=%u)",
                    i, desc.descriptorSetDescsCount, device->maxBoundDescriptorSets);
                return;
            }
            setLayoutHandles.emplace_back(setLayout->vk);
        }

        if (setLayoutHandles.size() > device->maxBoundDescriptorSets) {
            logVulkanDiagnostic(
                "vkCreatePipelineLayout aborted: requested %u descriptor sets exceeds device limit %u",
                uint32_t(setLayoutHandles.size()), device->maxBoundDescriptorSets);
            return;
        }

        layoutInfo.pSetLayouts = !setLayoutHandles.empty() ? setLayoutHandles.data() : nullptr;
        layoutInfo.setLayoutCount = uint32_t(setLayoutHandles.size());

        VkResult res = vkCreatePipelineLayout(device->vk, &layoutInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic(
                "vkCreatePipelineLayout failed: res=0x%X sets=%u maxSets=%u pushRanges=%u",
                res, uint32_t(setLayoutHandles.size()), device->maxBoundDescriptorSets,
                uint32_t(pushConstantRanges.size()));
            logVulkanDiagnostic("vkCreatePipelineLayout failed with error code 0x%X.", res);
            return;
        }
    }

    VulkanPipelineLayout::~VulkanPipelineLayout() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroyPipelineLayout(device->vk, vk, nullptr);
        }

        for (VulkanDescriptorSetLayout *setLayout : descriptorSetLayouts) {
            delete setLayout;
        }
    }

    // VulkanShader

    VulkanShader::VulkanShader(VulkanDevice *device, const void *data, uint64_t size, const char *entryPointName, RenderShaderFormat format) {
        assert(device != nullptr);
        assert(data != nullptr);
        assert(size > 0);
        assert(format != RenderShaderFormat::UNKNOWN);
        assert(format == RenderShaderFormat::SPIRV);

        this->device = device;
        this->format = format;
        this->entryPointName = (entryPointName != nullptr) ? std::string(entryPointName) : std::string();

        VkShaderModuleCreateInfo shaderInfo = {};
        shaderInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        shaderInfo.pCode = reinterpret_cast<const uint32_t *>(data);
        shaderInfo.codeSize = size;
        std::unique_lock<std::mutex> shaderLock(device->pipelineCacheMutex, std::defer_lock);
        if (shouldSerializePipelineCreation(device)) {
            shaderLock.lock();
        }
        VkResult res = vkCreateShaderModule(device->vk, &shaderInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkCreateShaderModule failed with error code 0x%X (size %llu, entryPoint \"%s\", vendor 0x%04X device 0x%04X driver 0x%08X).",
                    res, static_cast<unsigned long long>(size), entryPointName ? entryPointName : "main",
                    device->physicalDeviceProperties.vendorID, device->physicalDeviceProperties.deviceID,
                    device->physicalDeviceProperties.driverVersion);
            return;
        }
    }

    VulkanShader::~VulkanShader() {
        if (vk != VK_NULL_HANDLE) {
            std::unique_lock<std::mutex> shaderLock(device->pipelineCacheMutex, std::defer_lock);
            if (shouldSerializePipelineCreation(device)) {
                shaderLock.lock();
            }
            vkDestroyShaderModule(device->vk, vk, nullptr);
        }
    }

    void VulkanShader::setName(const std::string &name) {
        setObjectName(device->vk, VK_OBJECT_TYPE_SHADER_MODULE, uint64_t(vk), name);
    }

    // VulkanSampler

    VulkanSampler::VulkanSampler(VulkanDevice *device, const RenderSamplerDesc &desc) {
        assert(device != nullptr);

        this->device = device;

        VkSamplerCreateInfo samplerInfo = {};
        samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        samplerInfo.minFilter = toVk(desc.minFilter);
        samplerInfo.magFilter = toVk(desc.magFilter);
        samplerInfo.mipmapMode = toVk(desc.mipmapMode);
        samplerInfo.addressModeU = toVk(desc.addressU, device->capabilities.samplerMirrorClampToEdge);
        samplerInfo.addressModeV = toVk(desc.addressV, device->capabilities.samplerMirrorClampToEdge);
        samplerInfo.addressModeW = toVk(desc.addressW, device->capabilities.samplerMirrorClampToEdge);
        samplerInfo.mipLodBias = desc.mipLODBias;
        samplerInfo.anisotropyEnable = desc.anisotropyEnabled;
        samplerInfo.maxAnisotropy = float(desc.maxAnisotropy);
        samplerInfo.compareEnable = desc.comparisonEnabled;
        samplerInfo.compareOp = toVk(desc.comparisonFunc);
        samplerInfo.minLod = desc.minLOD;
        samplerInfo.maxLod = desc.maxLOD;
        samplerInfo.borderColor = toVk(desc.borderColor);
        samplerInfo.unnormalizedCoordinates = VK_FALSE;

        VkResult res = vkCreateSampler(device->vk, &samplerInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkCreateSampler failed with error code 0x%X.", res);
            return;
        }
    }

    VulkanSampler::~VulkanSampler() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroySampler(device->vk, vk, nullptr);
        }
    }

    // VulkanPipeline

    VulkanPipeline::VulkanPipeline(VulkanDevice *device, Type type) {
        assert(device != nullptr);
        assert(type != Type::Unknown);

        this->device = device;
        this->type = type;
    }

    VulkanPipeline::~VulkanPipeline() { }

    // VulkanComputePipeline

    VulkanComputePipeline::VulkanComputePipeline(VulkanDevice *device, const RenderComputePipelineDesc &desc) : VulkanPipeline(device, Type::Compute) {
        assert(desc.computeShader != nullptr);
        assert(desc.pipelineLayout != nullptr);
        assert((desc.threadGroupSizeX > 0) && (desc.threadGroupSizeY > 0) && (desc.threadGroupSizeZ > 0));

        std::vector<VkSpecializationMapEntry> specEntries(desc.specConstantsCount);
        std::vector<uint32_t> specData(desc.specConstantsCount);
        VkSpecializationInfo specInfo = {};
        fillSpecInfo(desc.specConstants, desc.specConstantsCount, specInfo, specEntries.data(), specData.data());

        const VulkanShader *computeShader = static_cast<const VulkanShader *>(desc.computeShader);
        VkPipelineShaderStageCreateInfo stageInfo = {};
        stageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stageInfo.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        stageInfo.module = computeShader->vk;
        stageInfo.pName = computeShader->entryPointName.c_str();
        stageInfo.pSpecializationInfo = (specInfo.mapEntryCount > 0) ? &specInfo : nullptr;

        const VulkanPipelineLayout *pipelineLayout = static_cast<const VulkanPipelineLayout *>(desc.pipelineLayout);
        VkComputePipelineCreateInfo pipelineInfo = {};
        pipelineInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        pipelineInfo.layout = pipelineLayout->vk;
        pipelineInfo.stage = stageInfo;

        std::unique_lock<std::mutex> pipelineLock(device->pipelineCacheMutex, std::defer_lock);
        if (shouldSerializePipelineCreation(device)) {
            pipelineLock.lock();
        }

        VkResult res = vkCreateComputePipelines(device->vk, device->pipelineCache, 1, &pipelineInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkCreateComputePipelines failed with error code 0x%X (entryPoint \"%s\", vendor 0x%04X device 0x%04X driver 0x%08X, cache %p).",
                    res, computeShader->entryPointName.c_str(), device->physicalDeviceProperties.vendorID,
                    device->physicalDeviceProperties.deviceID, device->physicalDeviceProperties.driverVersion,
                    reinterpret_cast<void *>(device->pipelineCache));
            return;
        }
        device->pipelineCacheCreations.fetch_add(1, std::memory_order_relaxed);
    }

    VulkanComputePipeline::~VulkanComputePipeline() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroyPipeline(device->vk, vk, nullptr);
        }
    }

    void VulkanComputePipeline::setName(const std::string &name) {
        setObjectName(device->vk, VK_OBJECT_TYPE_PIPELINE, uint64_t(vk), name);
    }

    RenderPipelineProgram VulkanComputePipeline::getProgram(const std::string &name) const {
        assert(false && "Compute pipelines can't retrieve shader programs.");
        return RenderPipelineProgram();
    }

    // VulkanGraphicsPipeline

    VulkanGraphicsPipeline::VulkanGraphicsPipeline(VulkanDevice *device, const RenderGraphicsPipelineDesc &desc) : VulkanPipeline(device, Type::Graphics) {
        assert(desc.pipelineLayout != nullptr);

        thread_local std::vector<VkPipelineShaderStageCreateInfo> stages;
        stages.clear();

        std::vector<VkSpecializationMapEntry> specEntries(desc.specConstantsCount);
        std::vector<uint32_t> specData(desc.specConstantsCount);
        VkSpecializationInfo specInfo = {};
        fillSpecInfo(desc.specConstants, desc.specConstantsCount, specInfo, specEntries.data(), specData.data());

        const VkSpecializationInfo *pSpecInfo = (specInfo.mapEntryCount > 0) ? &specInfo : nullptr;
        if (desc.vertexShader != nullptr) {
            const VulkanShader *vertexShader = static_cast<const VulkanShader *>(desc.vertexShader);
            VkPipelineShaderStageCreateInfo stageInfo = {};
            stageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stageInfo.stage = VK_SHADER_STAGE_VERTEX_BIT;
            stageInfo.module = vertexShader->vk;
            stageInfo.pName = vertexShader->entryPointName.c_str();
            stageInfo.pSpecializationInfo = pSpecInfo;
            stages.emplace_back(stageInfo);
        }

        if (desc.geometryShader != nullptr) {
            const VulkanShader *geometryShader = static_cast<const VulkanShader *>(desc.geometryShader);
            VkPipelineShaderStageCreateInfo stageInfo = {};
            stageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stageInfo.stage = VK_SHADER_STAGE_GEOMETRY_BIT;
            stageInfo.module = geometryShader->vk;
            stageInfo.pName = geometryShader->entryPointName.c_str();
            stageInfo.pSpecializationInfo = pSpecInfo;
            stages.emplace_back(stageInfo);
        }

        if (desc.pixelShader != nullptr) {
            const VulkanShader *pixelShader = static_cast<const VulkanShader *>(desc.pixelShader);
            VkPipelineShaderStageCreateInfo stageInfo = {};
            stageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stageInfo.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stageInfo.module = pixelShader->vk;
            stageInfo.pName = pixelShader->entryPointName.c_str();
            stageInfo.pSpecializationInfo = pSpecInfo;
            stages.emplace_back(stageInfo);
        }

        thread_local std::vector<VkVertexInputBindingDescription> vertexBindings;
        thread_local std::vector<VkVertexInputAttributeDescription> vertexAttributes;
        vertexBindings.clear();
        vertexAttributes.clear();

        for (uint32_t i = 0; i < desc.inputSlotsCount; i++) {
            const RenderInputSlot &inputSlot = desc.inputSlots[i];
            VkVertexInputBindingDescription binding = {};
            binding.binding = inputSlot.index;
            binding.stride = inputSlot.stride;
            binding.inputRate = toVk(inputSlot.classification);
            vertexBindings.emplace_back(binding);
        }

        for (uint32_t i = 0; i < desc.inputElementsCount; i++) {
            const RenderInputElement &inputElement = desc.inputElements[i];
            VkVertexInputAttributeDescription attribute = {};
            attribute.location = inputElement.location;
            attribute.binding = inputElement.slotIndex;
            attribute.format = toVk(inputElement.format);
            if (inputElement.semanticIndex & 0x100u) {
                VkFormat scaled = attribute.format;
                switch (attribute.format) {
                case VK_FORMAT_R8G8B8A8_UINT: scaled = VK_FORMAT_R8G8B8A8_USCALED; break;
                case VK_FORMAT_R8G8B8A8_SINT: scaled = VK_FORMAT_R8G8B8A8_SSCALED; break;
                case VK_FORMAT_R8G8_UINT: scaled = VK_FORMAT_R8G8_USCALED; break;
                case VK_FORMAT_R8G8_SINT: scaled = VK_FORMAT_R8G8_SSCALED; break;
                case VK_FORMAT_R8_UINT: scaled = VK_FORMAT_R8_USCALED; break;
                case VK_FORMAT_R8_SINT: scaled = VK_FORMAT_R8_SSCALED; break;
                case VK_FORMAT_R16G16B16A16_UINT: scaled = VK_FORMAT_R16G16B16A16_USCALED; break;
                case VK_FORMAT_R16G16B16A16_SINT: scaled = VK_FORMAT_R16G16B16A16_SSCALED; break;
                case VK_FORMAT_R16G16_UINT: scaled = VK_FORMAT_R16G16_USCALED; break;
                case VK_FORMAT_R16G16_SINT: scaled = VK_FORMAT_R16G16_SSCALED; break;
                case VK_FORMAT_R16_UINT: scaled = VK_FORMAT_R16_USCALED; break;
                case VK_FORMAT_R16_SINT: scaled = VK_FORMAT_R16_SSCALED; break;
                default: break;
                }
                if (scaled != attribute.format && device->supportsScaledVertexFormat(scaled)) {
                    attribute.format = scaled;
                }
            } // WoS port
            attribute.offset = inputElement.alignedByteOffset;
            vertexAttributes.emplace_back(attribute);
        }

        VkPipelineVertexInputStateCreateInfo vertexInput = {};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        vertexInput.pVertexBindingDescriptions = !vertexBindings.empty() ? vertexBindings.data() : nullptr;
        vertexInput.vertexBindingDescriptionCount = uint32_t(vertexBindings.size());
        vertexInput.pVertexAttributeDescriptions = !vertexAttributes.empty() ? vertexAttributes.data() : nullptr;
        vertexInput.vertexAttributeDescriptionCount = uint32_t(vertexAttributes.size());

        VkPipelineInputAssemblyStateCreateInfo inputAssembly = {};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = toVk(desc.primitiveTopology);
        if (desc.primitiveTopology == RenderPrimitiveTopology::LINE_STRIP || desc.primitiveTopology == RenderPrimitiveTopology::TRIANGLE_STRIP) {
            inputAssembly.primitiveRestartEnable = VK_TRUE;
        }

        // WoS port: every pipeline and command buffer pass uses a single viewport and scissor.
        // Setting viewportCount/scissorCount = renderTargetCount (2..4 on MRT draws, 0 on empty)
        // violated VUID-vkCmdDraw-viewportCount-03417 and triggered the Mali-G720 (90214b78e0ca250d)
        // vkCmdSetViewport crash (x23 = 2, walk past 0x6d000 cmd slab at x2 = 0x485e).
        VkPipelineViewportStateCreateInfo viewportState = {};
        viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        viewportState.viewportCount = 1;
        viewportState.scissorCount = 1;

        VkPipelineRasterizationStateCreateInfo rasterization = {};
        rasterization.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        rasterization.depthClampEnable = (!desc.depthClipEnabled && device->depthClampSupported);
        rasterization.rasterizerDiscardEnable = VK_FALSE;
        rasterization.polygonMode = toVk(desc.fillMode);
        rasterization.lineWidth = 1.0f;
        rasterization.cullMode = toVk(desc.cullMode);
        rasterization.frontFace = toVk(desc.frontFace);

        if (desc.dynamicDepthBiasEnabled) {
            rasterization.depthBiasEnable = true;
        }
        else if ((desc.depthBias != 0) || (desc.depthBiasClamp != 0.0f) || (desc.slopeScaledDepthBias != 0.0f)) {
            rasterization.depthBiasEnable = true;
            rasterization.depthBiasConstantFactor = float(desc.depthBias);
            rasterization.depthBiasClamp = desc.depthBiasClamp;
            rasterization.depthBiasSlopeFactor = desc.slopeScaledDepthBias;
        }

        thread_local std::vector<VkSampleLocationEXT> sampleLocationVector;
        VkSampleLocationsInfoEXT sampleLocationsInfo = {};
        VkPipelineSampleLocationsStateCreateInfoEXT sampleLocations = {};
        const void *multisamplingNext = nullptr;
        if (desc.multisampling.sampleLocationsEnabled) {
            const float *coordinateRange = device->sampleLocationProperties.sampleLocationCoordinateRange;
            const float coordinateBase = coordinateRange[0];
            const float coordinateSpace = (coordinateRange[1] - coordinateRange[0]) / 15.0f;
            sampleLocationVector.resize(desc.multisampling.sampleCount);
            for (uint32_t i = 0; i < desc.multisampling.sampleCount; i++) {
                const RenderMultisamplingLocation &location = desc.multisampling.sampleLocations[i];
                sampleLocationVector[i].x = coordinateBase + (location.x + 8) * coordinateSpace;
                sampleLocationVector[i].y = coordinateBase + (location.y + 8) * coordinateSpace;
            }

            sampleLocationsInfo.sType = VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT;
            sampleLocationsInfo.sampleLocationsPerPixel = VkSampleCountFlagBits(desc.multisampling.sampleCount);
            sampleLocationsInfo.sampleLocationGridSize.width = 1;
            sampleLocationsInfo.sampleLocationGridSize.height = 1;
            sampleLocationsInfo.sampleLocationsCount = uint32_t(sampleLocationVector.size());
            sampleLocationsInfo.pSampleLocations = sampleLocationVector.data();

            sampleLocations.sType = VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT;
            sampleLocations.sampleLocationsEnable = true;
            sampleLocations.sampleLocationsInfo = sampleLocationsInfo;
            multisamplingNext = &sampleLocations;
        }

        VkPipelineMultisampleStateCreateInfo multisampling = {};
        multisampling.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        multisampling.pNext = multisamplingNext;
        multisampling.rasterizationSamples = VkSampleCountFlagBits(desc.multisampling.sampleCount);
        multisampling.alphaToCoverageEnable = desc.alphaToCoverageEnabled;

        thread_local std::vector<VkPipelineColorBlendAttachmentState> colorBlendAttachments;
        colorBlendAttachments.clear();

        for (uint32_t i = 0; i < desc.renderTargetCount; i++) {
            VkPipelineColorBlendAttachmentState attachment = {};
            const RenderBlendDesc &blendDesc = desc.renderTargetBlend[i];
            attachment.blendEnable = blendDesc.blendEnabled;
            attachment.srcColorBlendFactor = toVk(blendDesc.srcBlend);
            attachment.dstColorBlendFactor = toVk(blendDesc.dstBlend);
            attachment.colorBlendOp = toVk(blendDesc.blendOp);
            attachment.srcAlphaBlendFactor = toVk(blendDesc.srcBlendAlpha);
            attachment.dstAlphaBlendFactor = toVk(blendDesc.dstBlendAlpha);
            attachment.alphaBlendOp = toVk(blendDesc.blendOpAlpha);
            attachment.colorWriteMask = blendDesc.renderTargetWriteMask;
            colorBlendAttachments.emplace_back(attachment);
        }

        VkPipelineColorBlendStateCreateInfo colorBlend = {};
        colorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        colorBlend.logicOpEnable = desc.logicOpEnabled;
        colorBlend.logicOp = toVk(desc.logicOp);
        colorBlend.pAttachments = !colorBlendAttachments.empty() ? colorBlendAttachments.data() : nullptr;
        colorBlend.attachmentCount = uint32_t(colorBlendAttachments.size());
        
        VkPipelineDepthStencilStateCreateInfo depthStencil = {};
        depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        depthStencil.depthTestEnable = desc.depthEnabled;
        depthStencil.depthWriteEnable = desc.depthWriteEnabled;
        depthStencil.depthCompareOp = toVk(desc.depthFunction);
        depthStencil.depthBoundsTestEnable = VK_FALSE;
        depthStencil.minDepthBounds = 0.0f;
        depthStencil.maxDepthBounds = 1.0f;
        depthStencil.stencilTestEnable = desc.stencilEnabled;
        depthStencil.front.passOp = toVk(desc.stencilFrontFace.passOp);
        depthStencil.front.failOp = toVk(desc.stencilFrontFace.failOp);
        depthStencil.front.depthFailOp = toVk(desc.stencilFrontFace.depthFailOp);
        depthStencil.front.compareOp = toVk(desc.stencilFrontFace.compareFunction);
        depthStencil.front.compareMask = desc.stencilReadMask;
        depthStencil.front.writeMask = desc.stencilWriteMask;
        depthStencil.front.reference = desc.stencilReference;
        depthStencil.back.passOp = toVk(desc.stencilBackFace.passOp);
        depthStencil.back.failOp = toVk(desc.stencilBackFace.failOp);
        depthStencil.back.depthFailOp = toVk(desc.stencilBackFace.depthFailOp);
        depthStencil.back.compareOp = toVk(desc.stencilBackFace.compareFunction);
        depthStencil.back.compareMask = desc.stencilReadMask;
        depthStencil.back.writeMask = desc.stencilWriteMask;
        depthStencil.back.reference = desc.stencilReference;

        thread_local std::vector<VkDynamicState> dynamicStates;
        dynamicStates.clear();
        dynamicStates.emplace_back(VK_DYNAMIC_STATE_VIEWPORT);
        dynamicStates.emplace_back(VK_DYNAMIC_STATE_SCISSOR);

        if (desc.dynamicDepthBiasEnabled) {
            dynamicStates.emplace_back(VK_DYNAMIC_STATE_DEPTH_BIAS);
        }

        // WoS port: enable dynamic Fragment Shading Rate only on color+depth pipelines so
        // blits, resolves, bloom (small 16f), tonemap (full 8), and UI/present ALWAYS stay 1x1.
        if (device->fragmentShadingRateSupported && desc.renderTargetCount > 0 &&
            desc.depthTargetFormat != RenderFormat::UNKNOWN) {
            dynamicStates.emplace_back(VK_DYNAMIC_STATE_FRAGMENT_SHADING_RATE_KHR);
        }

        VkPipelineDynamicStateCreateInfo dynamicState = {};
        dynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        dynamicState.pDynamicStates = dynamicStates.data();
        dynamicState.dynamicStateCount = static_cast<uint32_t>(dynamicStates.size());

        thread_local std::vector<VkFormat> renderTargetFormats;
        renderTargetFormats.resize(desc.renderTargetCount);
        for (uint32_t i = 0; i < desc.renderTargetCount; i++) {
            renderTargetFormats[i] = toVk(desc.renderTargetFormat[i]);
        }

        std::unique_lock<std::mutex> pipelineLock(device->pipelineCacheMutex, std::defer_lock);
        if (shouldSerializePipelineCreation(device)) {
            pipelineLock.lock();
        }

        renderPass = createRenderPass(device, renderTargetFormats.data(), desc.renderTargetCount, toVk(desc.depthTargetFormat), VkSampleCountFlagBits(desc.multisampling.sampleCount));
        if (renderPass == VK_NULL_HANDLE) {
            return;
        }

        const VulkanPipelineLayout *pipelineLayout = static_cast<const VulkanPipelineLayout *>(desc.pipelineLayout);
        VkGraphicsPipelineCreateInfo pipelineInfo = {};
        pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        pipelineInfo.pStages = stages.data();
        pipelineInfo.stageCount = uint32_t(stages.size());
        pipelineInfo.pVertexInputState = &vertexInput;
        pipelineInfo.pInputAssemblyState = &inputAssembly;
        pipelineInfo.pViewportState = &viewportState;
        pipelineInfo.pRasterizationState = &rasterization;
        pipelineInfo.pMultisampleState = &multisampling;
        pipelineInfo.pColorBlendState = &colorBlend;
        pipelineInfo.pDepthStencilState = &depthStencil;
        pipelineInfo.pDynamicState = &dynamicState;
        pipelineInfo.layout = pipelineLayout->vk;
        pipelineInfo.renderPass = renderPass;

        const bool stock_adreno = isStockAdrenoVulkanDevice(device);
        const bool stock_adreno_trace = isAffectedStockAdrenoGLNextCrashDriver(device);
        if (stock_adreno_trace) {
            char formats[128] = {};
            size_t pos = 0;
            for (uint32_t i = 0; i < desc.renderTargetCount && i < 4 && pos + 12 < sizeof(formats); i++) {
                pos += snprintf(formats + pos, sizeof(formats) - pos, "%s0x%X", i ? "," : "",
                                static_cast<uint32_t>(renderTargetFormats[i]));
            }
            const RenderBlendDesc &blend0 = desc.renderTargetBlend[0];
            logVulkanDiagnostic(
                "[pso] stock Adreno GLNext vkCreateGraphicsPipelines BEGIN tag=%s vs=%016llx ps=%016llx spec=%#x "
                "rtCount=%u rt=[%s] depthFmt=0x%X samples=%u topo=%u cull=%u front=%u fill=%u "
                "depth=%u/%u func=%u bias=%d slope=%.4f clip=%u stencil=%u/%02x/%02x/ref%u "
                "blend0=%u/%u/%u/%u/%u/%u/%u mask=%#x a2c=%u stages=%u renderPass=%p cache=%p",
                desc.debugTag ? desc.debugTag : "?",
                static_cast<unsigned long long>(desc.debugVertexShaderHash),
                static_cast<unsigned long long>(desc.debugPixelShaderHash),
                desc.debugSpecConstant, desc.renderTargetCount, formats,
                static_cast<uint32_t>(toVk(desc.depthTargetFormat)),
                static_cast<uint32_t>(desc.multisampling.sampleCount),
                static_cast<uint32_t>(desc.primitiveTopology),
                static_cast<uint32_t>(desc.cullMode), static_cast<uint32_t>(desc.frontFace),
                static_cast<uint32_t>(desc.fillMode), desc.depthEnabled ? 1u : 0u,
                desc.depthWriteEnabled ? 1u : 0u, static_cast<uint32_t>(desc.depthFunction),
                desc.depthBias, desc.slopeScaledDepthBias, desc.depthClipEnabled ? 1u : 0u,
                desc.stencilEnabled ? 1u : 0u, desc.stencilReadMask, desc.stencilWriteMask,
                desc.stencilReference, blend0.blendEnabled ? 1u : 0u,
                static_cast<uint32_t>(blend0.srcBlend), static_cast<uint32_t>(blend0.dstBlend),
                static_cast<uint32_t>(blend0.blendOp), static_cast<uint32_t>(blend0.srcBlendAlpha),
                static_cast<uint32_t>(blend0.dstBlendAlpha),
                static_cast<uint32_t>(blend0.blendOpAlpha), blend0.renderTargetWriteMask,
                desc.alphaToCoverageEnabled ? 1u : 0u, static_cast<uint32_t>(stages.size()),
                reinterpret_cast<void *>(renderPass), reinterpret_cast<void *>(device->pipelineCache));
        }

        const VkPipelineCache activeCache =
            device->pipelineCacheDisabled.load(std::memory_order_acquire)
                ? VK_NULL_HANDLE
                : device->pipelineCache;
        VkResult res = vkCreateGraphicsPipelines(device->vk, activeCache, 1, &pipelineInfo, nullptr, &vk);
        if (res != VK_SUCCESS && stock_adreno && !stock_adreno_trace &&
            desc.debugTag != nullptr && std::strcmp(desc.debugTag, "guest-draw") == 0) {
            // One-time A/B isolation probe for Qualcomm stock Adreno drivers returning
            // VK_ERROR_UNKNOWN (0xFFFFFFF3) on guest-draw pipelines. Runs at most once per
            // process and auto-disables VkPipelineCache if nullCache succeeds.
            if (!device->guestPsoProbeDone.exchange(true, std::memory_order_acq_rel)) {
                VkResult rNullCache = vkCreateGraphicsPipelines(device->vk, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &vk);
                if (rNullCache == VK_SUCCESS) {
                    device->pipelineCacheDisabled.store(true, std::memory_order_release);
                    logVulkanDiagnostic(
                        "[pso-probe] vs=%016llx ps=%016llx nullCache=0x0 -> auto-disabled VkPipelineCache!",
                        static_cast<unsigned long long>(desc.debugVertexShaderHash),
                        static_cast<unsigned long long>(desc.debugPixelShaderHash));
                    device->pipelineCacheCreations.fetch_add(1, std::memory_order_relaxed);
                    return;
                }

                VkGraphicsPipelineCreateInfo probeInfo = pipelineInfo;
                VkPipeline tmp = VK_NULL_HANDLE;

                // Probe 2: flat raster/depth/blend state
                VkPipelineRasterizationStateCreateInfo flatRast = rasterization;
                flatRast.depthClampEnable = VK_FALSE;
                flatRast.cullMode = VK_CULL_MODE_NONE;
                flatRast.depthBiasEnable = VK_FALSE;
                VkPipelineDepthStencilStateCreateInfo flatDs = depthStencil;
                flatDs.depthTestEnable = VK_FALSE;
                flatDs.depthWriteEnable = VK_FALSE;
                flatDs.stencilTestEnable = VK_FALSE;
                std::vector<VkPipelineColorBlendAttachmentState> flatAtt(colorBlendAttachments.size());
                for (size_t i = 0; i < flatAtt.size(); ++i) {
                    flatAtt[i].colorWriteMask = 0xF;
                }
                VkPipelineColorBlendStateCreateInfo flatBlend = colorBlend;
                flatBlend.logicOpEnable = VK_FALSE;
                flatBlend.pAttachments = flatAtt.empty() ? nullptr : flatAtt.data();
                probeInfo.pRasterizationState = &flatRast;
                probeInfo.pDepthStencilState = &flatDs;
                probeInfo.pColorBlendState = &flatBlend;
                VkResult rFlat = vkCreateGraphicsPipelines(device->vk, VK_NULL_HANDLE, 1, &probeInfo, nullptr, &tmp);
                if (tmp != VK_NULL_HANDLE) { vkDestroyPipeline(device->vk, tmp, nullptr); tmp = VK_NULL_HANDLE; }

                // Probe 3: empty vertex input state
                VkPipelineVertexInputStateCreateInfo emptyVtx = {};
                emptyVtx.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
                probeInfo = pipelineInfo;
                probeInfo.pVertexInputState = &emptyVtx;
                VkResult rNoVtx = vkCreateGraphicsPipelines(device->vk, VK_NULL_HANDLE, 1, &probeInfo, nullptr, &tmp);
                if (tmp != VK_NULL_HANDLE) { vkDestroyPipeline(device->vk, tmp, nullptr); tmp = VK_NULL_HANDLE; }

                // Probe 4: VS-only with rasterizerDiscardEnable
                VkPipelineRasterizationStateCreateInfo discRast = flatRast;
                discRast.rasterizerDiscardEnable = VK_TRUE;
                probeInfo = pipelineInfo;
                probeInfo.stageCount = stages.empty() ? 0u : 1u;
                probeInfo.pRasterizationState = &discRast;
                probeInfo.pColorBlendState = nullptr;
                probeInfo.pDepthStencilState = nullptr;
                VkResult rVsOnly = vkCreateGraphicsPipelines(device->vk, VK_NULL_HANDLE, 1, &probeInfo, nullptr, &tmp);
                if (tmp != VK_NULL_HANDLE) { vkDestroyPipeline(device->vk, tmp, nullptr); tmp = VK_NULL_HANDLE; }

                // Probe 5: empty pipeline layout (0 sets, 0 push constants)
                VkResult rEmptyLayout = VK_ERROR_UNKNOWN;
                VkPipelineLayoutCreateInfo emptyLi = {};
                emptyLi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
                VkPipelineLayout emptyPl = VK_NULL_HANDLE;
                if (vkCreatePipelineLayout(device->vk, &emptyLi, nullptr, &emptyPl) == VK_SUCCESS) {
                    probeInfo = pipelineInfo;
                    probeInfo.layout = emptyPl;
                    rEmptyLayout = vkCreateGraphicsPipelines(device->vk, VK_NULL_HANDLE, 1, &probeInfo, nullptr, &tmp);
                    if (tmp != VK_NULL_HANDLE) { vkDestroyPipeline(device->vk, tmp, nullptr); tmp = VK_NULL_HANDLE; }
                    vkDestroyPipelineLayout(device->vk, emptyPl, nullptr);
                }

                // Probe 6: VS stage compiled via empty layout + discard + empty vertex input
                VkResult rBareVs = VK_ERROR_UNKNOWN;
                if (vkCreatePipelineLayout(device->vk, &emptyLi, nullptr, &emptyPl) == VK_SUCCESS) {
                    probeInfo = pipelineInfo;
                    probeInfo.layout = emptyPl;
                    probeInfo.stageCount = stages.empty() ? 0u : 1u;
                    probeInfo.pVertexInputState = &emptyVtx;
                    probeInfo.pRasterizationState = &discRast;
                    probeInfo.pColorBlendState = nullptr;
                    probeInfo.pDepthStencilState = nullptr;
                    rBareVs = vkCreateGraphicsPipelines(device->vk, VK_NULL_HANDLE, 1, &probeInfo, nullptr, &tmp);
                    if (tmp != VK_NULL_HANDLE) { vkDestroyPipeline(device->vk, tmp, nullptr); tmp = VK_NULL_HANDLE; }
                    vkDestroyPipelineLayout(device->vk, emptyPl, nullptr);
                }

                logVulkanDiagnostic(
                    "[pso-probe] vs=%016llx ps=%016llx nullCache=0x%X flatState=0x%X noVtx=0x%X "
                    "vsOnly=0x%X emptyLayout=0x%X bareVs=0x%X stages=%u vtxAttrs=%u",
                    static_cast<unsigned long long>(desc.debugVertexShaderHash),
                    static_cast<unsigned long long>(desc.debugPixelShaderHash),
                    rNullCache, rFlat, rNoVtx, rVsOnly, rEmptyLayout, rBareVs,
                    static_cast<uint32_t>(stages.size()),
                    static_cast<uint32_t>(vertexAttributes.size()));
            }
        }
        if (res != VK_SUCCESS) {
            if (stock_adreno) {
                static std::atomic<uint32_t> stock_failure_logs{0};
                if (stock_failure_logs.fetch_add(1, std::memory_order_relaxed) < 16) {
                    logVulkanDiagnostic(
                        "[pso] stock Adreno vkCreateGraphicsPipelines FAILED result=0x%X tag=%s vs=%016llx "
                        "ps=%016llx spec=%#x rtCount=%u depthFmt=0x%X samples=%u topo=%u cull=%u front=%u "
                        "device=0x%x driver=0x%x",
                        res, desc.debugTag ? desc.debugTag : "?",
                        static_cast<unsigned long long>(desc.debugVertexShaderHash),
                        static_cast<unsigned long long>(desc.debugPixelShaderHash),
                        desc.debugSpecConstant, desc.renderTargetCount,
                        static_cast<uint32_t>(toVk(desc.depthTargetFormat)),
                        static_cast<uint32_t>(desc.multisampling.sampleCount),
                        static_cast<uint32_t>(desc.primitiveTopology),
                        static_cast<uint32_t>(desc.cullMode), static_cast<uint32_t>(desc.frontFace),
                        device->physicalDeviceProperties.deviceID,
                        device->physicalDeviceProperties.driverVersion);
                }
            }
            char formats[128] = {};
            size_t pos = 0;
            for (uint32_t i = 0; i < desc.renderTargetCount && pos + 12 < sizeof(formats); i++) {
                pos += snprintf(formats + pos, sizeof(formats) - pos, "%s0x%X", i ? "," : "", static_cast<uint32_t>(renderTargetFormats[i]));
            }
            logVulkanDiagnostic("vkCreateGraphicsPipelines failed with error code 0x%X (rtCount %u formats [%s] depthFmt 0x%X samples %u stages %u (vs %p ps %p) layout %p renderPass %p cache %p; vendor 0x%04X device 0x%04X driver 0x%08X).",
                    res, desc.renderTargetCount, formats, static_cast<uint32_t>(toVk(desc.depthTargetFormat)),
                    static_cast<uint32_t>(desc.multisampling.sampleCount), static_cast<uint32_t>(stages.size()),
                    desc.vertexShader, desc.pixelShader, reinterpret_cast<void *>(pipelineLayout->vk),
                    reinterpret_cast<void *>(renderPass), reinterpret_cast<void *>(device->pipelineCache),
                    device->physicalDeviceProperties.vendorID, device->physicalDeviceProperties.deviceID,
                    device->physicalDeviceProperties.driverVersion);
            return;
        }
        device->pipelineCacheCreations.fetch_add(1, std::memory_order_relaxed);
    }

    VulkanGraphicsPipeline::~VulkanGraphicsPipeline() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroyPipeline(device->vk, vk, nullptr);
        }

        if (renderPass != VK_NULL_HANDLE) {
            vkDestroyRenderPass(device->vk, renderPass, nullptr);
        }
    }

    void VulkanGraphicsPipeline::setName(const std::string &name) {
        setObjectName(device->vk, VK_OBJECT_TYPE_PIPELINE, uint64_t(vk), name);
    }

    RenderPipelineProgram VulkanGraphicsPipeline::getProgram(const std::string &name) const {
        assert(false && "Graphics pipelines can't retrieve shader programs.");
        return RenderPipelineProgram();
    }

    VkRenderPass VulkanGraphicsPipeline::createRenderPass(VulkanDevice *device, const VkFormat *renderTargetFormat, uint32_t renderTargetCount, VkFormat depthTargetFormat, VkSampleCountFlagBits sampleCount) {
        VkRenderPass renderPass = VK_NULL_HANDLE;
        VkSubpassDescription subpass = {};
        VkAttachmentReference depthReference = {};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;

        thread_local std::vector<VkAttachmentDescription> attachments;
        thread_local std::vector<VkAttachmentReference> colorReferences;
        attachments.clear();
        colorReferences.clear();
        for (uint32_t i = 0; i < renderTargetCount; i++) {
            VkAttachmentReference reference = {};
            reference.attachment = uint32_t(attachments.size());
            reference.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            colorReferences.emplace_back(reference);

            VkAttachmentDescription attachment = {};
            attachment.format = renderTargetFormat[i];
            attachment.samples = sampleCount;
            attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            attachment.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            attachments.emplace_back(attachment);
        }

        subpass.pColorAttachments = !colorReferences.empty() ? colorReferences.data() : nullptr;
        subpass.colorAttachmentCount = uint32_t(colorReferences.size());

        if (depthTargetFormat != VK_FORMAT_UNDEFINED) {
            depthReference.attachment = uint32_t(attachments.size());
            depthReference.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            subpass.pDepthStencilAttachment = &depthReference;

            VkAttachmentDescription attachment = {};
            attachment.format = depthTargetFormat;
            attachment.samples = sampleCount;
            attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            attachment.stencilLoadOp = attachment.loadOp;
            attachment.stencilStoreOp = attachment.storeOp;
            attachment.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            attachment.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            attachments.emplace_back(attachment);
        }

        VkRenderPassCreateInfo passInfo = {};
        passInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        passInfo.pAttachments = !attachments.empty() ? attachments.data() : nullptr;
        passInfo.attachmentCount = uint32_t(attachments.size());
        passInfo.pSubpasses = &subpass;
        passInfo.subpassCount = 1;

        VkResult res = vkCreateRenderPass(device->vk, &passInfo, nullptr, &renderPass);
        if (res == VK_SUCCESS) {
            return renderPass;
        }
        else {
            char formats[128] = {};
            size_t pos = 0;
            for (uint32_t i = 0; i < renderTargetCount && pos + 12 < sizeof(formats); i++) {
                pos += snprintf(formats + pos, sizeof(formats) - pos, "%s0x%X", i ? "," : "",
                                static_cast<uint32_t>(renderTargetFormat[i]));
            }
            logVulkanDiagnostic("vkCreateRenderPass failed with error code 0x%X (rtCount %u formats [%s] depthFmt 0x%X samples %u).",
                    res, renderTargetCount, formats, static_cast<uint32_t>(depthTargetFormat),
                    static_cast<uint32_t>(sampleCount));
            if (isStockAdrenoVulkanDevice(device)) {
                static std::atomic<uint32_t> render_pass_logs{0};
                if (render_pass_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
                    logVulkanDiagnostic(
                        "[pso] stock Adreno vkCreateRenderPass FAILED result=0x%X rtCount=%u "
                        "rt=[%s] depthFmt=0x%X samples=%u device=0x%x driver=0x%x",
                        res, renderTargetCount, formats, static_cast<uint32_t>(depthTargetFormat),
                        static_cast<uint32_t>(sampleCount),
                        device->physicalDeviceProperties.deviceID,
                        device->physicalDeviceProperties.driverVersion);
                }
            }
            return VK_NULL_HANDLE;
        }
    }

    // VulkanRaytracingPipeline

    VulkanRaytracingPipeline::VulkanRaytracingPipeline(VulkanDevice *device, const RenderRaytracingPipelineDesc &desc, const RenderPipeline *previousPipeline) : VulkanPipeline(device, VulkanPipeline::Type::Raytracing) {
        assert(desc.pipelineLayout != nullptr);
        assert(!desc.stateUpdateEnabled && "State updates are not supported.");

        std::vector<VkPipelineShaderStageCreateInfo> shaderStages;
        std::vector<VkRayTracingShaderGroupCreateInfoKHR> shaderGroups;
        std::unordered_map<std::string, uint32_t> shaderIndices;

        // Prepare all the vectors for the spec constants beforehand so they're not re-allocated.
        std::vector<VkSpecializationMapEntry> specEntries;
        std::vector<uint32_t> specData;
        std::vector<VkSpecializationInfo> specInfo;
        for (uint32_t i = 0; i < desc.librariesCount; i++) {
            const RenderRaytracingPipelineLibrary &library = desc.libraries[i];
            for (uint32_t j = 0; j < library.symbolsCount; j++) {
                const RenderRaytracingPipelineLibrarySymbol &symbol = library.symbols[j];
                if (symbol.specConstantsCount == 0) {
                    continue;
                }

                for (uint32_t i = 0; i < symbol.specConstantsCount; i++) {
                    specEntries.emplace_back();
                    specData.emplace_back();
                }

                specInfo.emplace_back();
            }
        }

        uint32_t specConstantIndex = 0;
        uint32_t specConstantCursor = 0;
        for (uint32_t i = 0; i < desc.librariesCount; i++) {
            const RenderRaytracingPipelineLibrary &library = desc.libraries[i];
            assert(library.shader != nullptr);

            const VulkanShader *interfaceShader = static_cast<const VulkanShader *>(library.shader);
            for (uint32_t j = 0; j < library.symbolsCount; j++) {
                const RenderRaytracingPipelineLibrarySymbol &symbol = library.symbols[j];
                const bool isRaygen = (symbol.type == RenderRaytracingPipelineLibrarySymbolType::RAYGEN);
                const bool isMiss = (symbol.type == RenderRaytracingPipelineLibrarySymbolType::MISS);
                const uint32_t shaderStageIndex = uint32_t(shaderStages.size());
                const char *exportName = (symbol.exportName != nullptr) ? symbol.exportName : symbol.importName;
                if (isRaygen || isMiss) {
                    VkRayTracingShaderGroupCreateInfoKHR groupInfo = {};
                    groupInfo.sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
                    groupInfo.type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
                    groupInfo.closestHitShader = VK_SHADER_UNUSED_KHR;
                    groupInfo.anyHitShader = VK_SHADER_UNUSED_KHR;
                    groupInfo.intersectionShader = VK_SHADER_UNUSED_KHR;
                    groupInfo.generalShader = shaderStageIndex;
                    nameProgramMap[std::string(exportName)] = uint32_t(shaderGroups.size());
                    shaderGroups.emplace_back(groupInfo);
                }

                VkPipelineShaderStageCreateInfo stageInfo = {};
                stageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                stageInfo.pName = symbol.importName;
                stageInfo.module = interfaceShader->vk;
                stageInfo.stage = toStage(symbol.type);

                if (symbol.specConstantsCount > 0) {
                    stageInfo.pSpecializationInfo = &specInfo[specConstantIndex];
                    fillSpecInfo(symbol.specConstants, symbol.specConstantsCount, specInfo[specConstantIndex], &specEntries[specConstantCursor], &specData[specConstantCursor]);
                    specConstantCursor += symbol.specConstantsCount;
                    specConstantIndex++;
                }

                shaderIndices[std::string(exportName)] = uint32_t(shaderStages.size());
                shaderStages.emplace_back(stageInfo);
            }
        }

        for (uint32_t i = 0; i < desc.hitGroupsCount; i++) {
            auto getShaderIndex = [&](const char *name) {
                if (name != nullptr) {
                    auto it = shaderIndices.find(std::string(name));
                    assert(it != shaderIndices.end());
                    return it->second;
                }
                else {
                    return uint32_t(VK_SHADER_UNUSED_KHR);
                }
            };

            const RenderRaytracingPipelineHitGroup &hitGroup = desc.hitGroups[i];
            VkRayTracingShaderGroupCreateInfoKHR groupInfo = {};
            groupInfo.sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
            groupInfo.type = VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR;
            groupInfo.generalShader = VK_SHADER_UNUSED_KHR;
            groupInfo.closestHitShader = getShaderIndex(hitGroup.closestHitName);
            groupInfo.anyHitShader = getShaderIndex(hitGroup.anyHitName);
            groupInfo.intersectionShader = getShaderIndex(hitGroup.intersectionName);
            nameProgramMap[std::string(hitGroup.hitGroupName)] = uint32_t(shaderGroups.size());
            shaderGroups.emplace_back(groupInfo);
        }

        VkRayTracingPipelineInterfaceCreateInfoKHR interfaceInfo = {};
        interfaceInfo.sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_INTERFACE_CREATE_INFO_KHR;
        interfaceInfo.maxPipelineRayPayloadSize = desc.maxPayloadSize;
        interfaceInfo.maxPipelineRayHitAttributeSize = desc.maxAttributeSize;

        const VulkanPipelineLayout *pipelineLayout = static_cast<const VulkanPipelineLayout *>(desc.pipelineLayout);
        VkRayTracingPipelineCreateInfoKHR pipelineInfo = {};
        pipelineInfo.sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR;
        pipelineInfo.pStages = shaderStages.data();
        pipelineInfo.stageCount = static_cast<uint32_t>(shaderStages.size());
        pipelineInfo.pGroups = shaderGroups.data();
        pipelineInfo.groupCount = static_cast<uint32_t>(shaderGroups.size());
        pipelineInfo.maxPipelineRayRecursionDepth = desc.maxRecursionDepth;
        pipelineInfo.layout = pipelineLayout->vk;

        this->descriptorSetCount = uint32_t(pipelineLayout->descriptorSetLayouts.size());

        VkResult res = vkCreateRayTracingPipelinesKHR(device->vk, nullptr, nullptr, 1, &pipelineInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkCreateRayTracingPipelinesKHR failed with error code 0x%X.", res);
            return;
        }

        groupCount = pipelineInfo.groupCount;
    }
    
    VulkanRaytracingPipeline::~VulkanRaytracingPipeline() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroyPipeline(device->vk, vk, nullptr);
        }
    }

    void VulkanRaytracingPipeline::setName(const std::string &name) {
        setObjectName(device->vk, VK_OBJECT_TYPE_PIPELINE, uint64_t(vk), name);
    }

    RenderPipelineProgram VulkanRaytracingPipeline::getProgram(const std::string &name) const {
        auto it = nameProgramMap.find(name);
        assert((it != nameProgramMap.end()) && "Program must exist in the PSO.");
        return it->second;
    }

    // VulkanDescriptorSet

    VulkanDescriptorSet::VulkanDescriptorSet(VulkanDevice *device, const RenderDescriptorSetDesc &desc) {
        assert(device != nullptr);

        this->device = device;

        thread_local std::unordered_map<VkDescriptorType, uint32_t> typeCounts;
        typeCounts.clear();
        
        uint32_t boundlessRangeSize = 0;
        uint32_t rangeCount = desc.descriptorRangesCount;
        if (desc.lastRangeIsBoundless) {
            assert((desc.descriptorRangesCount > 0) && "There must be at least one descriptor set to define the last range as boundless.");

            // Ensure at least one entry is created for boundless ranges.
            boundlessRangeSize = std::max(desc.boundlessRangeSize, 1U);

            const RenderDescriptorRange &lastDescriptorRange = desc.descriptorRanges[desc.descriptorRangesCount - 1];
            typeCounts[toVk(lastDescriptorRange.type)] += boundlessRangeSize;
            rangeCount--;
        }

        for (uint32_t i = 0; i < rangeCount; i++) {
            const RenderDescriptorRange &descriptorRange = desc.descriptorRanges[i];
            typeCounts[toVk(descriptorRange.type)] += descriptorRange.count;
        }

        setLayout = new VulkanDescriptorSetLayout(device, desc);
        if (setLayout->vk == VK_NULL_HANDLE) {
            logVulkanDiagnostic("VulkanDescriptorSet aborted: setLayout->vk is VK_NULL_HANDLE");
            return;
        }

        bool allSamplers = (desc.descriptorRangesCount > 0);
        for (uint32_t i = 0; i < desc.descriptorRangesCount; i++) {
            if (desc.descriptorRanges[i].type != RenderDescriptorRangeType::SAMPLER) {
                allSamplers = false;
                break;
            }
        }
        const bool useUpdateAfterBind = allSamplers
            ? device->samplerUpdateAfterBindSupported
            : device->descriptorSampledImageUpdateAfterBindSupported;
        const bool useBindingFlags =
            device->descriptorIndexingSupported && desc.lastRangeIsBoundless &&
            (desc.descriptorRangesCount > 0);

        descriptorPool = createDescriptorPool(device, typeCounts, useBindingFlags && useUpdateAfterBind);
        if (descriptorPool == VK_NULL_HANDLE) {
            return;
        }

        VkDescriptorSetAllocateInfo allocateInfo = {};
        allocateInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocateInfo.descriptorPool = descriptorPool;
        allocateInfo.pSetLayouts = &setLayout->vk;
        allocateInfo.descriptorSetCount = 1;

        VkDescriptorSetVariableDescriptorCountAllocateInfo countInfo = {};
        if (useBindingFlags) {
            countInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO;
            countInfo.pDescriptorCounts = &boundlessRangeSize;
            countInfo.descriptorSetCount = 1;
            allocateInfo.pNext = &countInfo;
        }

        VkResult res = vkAllocateDescriptorSets(device->vk, &allocateInfo, &vk);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic(
                "vkAllocateDescriptorSets failed: res=0x%X bindingFlags=%d uab=%d boundlessSize=%u",
                res, useBindingFlags ? 1 : 0, useUpdateAfterBind ? 1 : 0, boundlessRangeSize);
            logVulkanDiagnostic("vkAllocateDescriptorSets failed with error code 0x%X.", res);
            return;
        }
    }

    VulkanDescriptorSet::~VulkanDescriptorSet() {
        if (descriptorPool != VK_NULL_HANDLE) {
            vkDestroyDescriptorPool(device->vk, descriptorPool, nullptr);
        }

        delete setLayout;
    }
    
    void VulkanDescriptorSet::setBuffer(uint32_t descriptorIndex, const RenderBuffer *buffer, uint64_t bufferSize, const RenderBufferStructuredView *bufferStructuredView, const RenderBufferFormattedView *bufferFormattedView) {
        if (buffer == nullptr) {
            return;
        }

        const VulkanBuffer *interfaceBuffer = static_cast<const VulkanBuffer *>(buffer);
        const VkBufferView *bufferView = nullptr;
        VkDescriptorBufferInfo bufferInfo = {};
        bufferInfo.buffer = interfaceBuffer->vk;
        bufferInfo.range = (bufferSize > 0) ? bufferSize : interfaceBuffer->desc.size;

        if (bufferFormattedView != nullptr) {
            assert((bufferStructuredView == nullptr) && "Can't use structured views and formatted views at the same time.");

            const VulkanBufferFormattedView *interfaceBufferFormattedView = static_cast<const VulkanBufferFormattedView *>(bufferFormattedView);
            bufferView = &interfaceBufferFormattedView->vk;
        }
        else if (bufferStructuredView != nullptr) {
            assert((bufferFormattedView == nullptr) && "Can't use structured views and formatted views at the same time.");
            assert(bufferStructuredView->structureByteStride > 0);

            bufferInfo.offset = bufferStructuredView->firstElement * bufferStructuredView->structureByteStride;
        }
        else {
            bufferInfo.offset = 0;
        }

        setDescriptor(descriptorIndex, &bufferInfo, nullptr, bufferView, nullptr);
    }

    void VulkanDescriptorSet::setTexture(uint32_t descriptorIndex, const RenderTexture *texture, const RenderTextureLayout textureLayout, const RenderTextureView *textureView) {
        if (texture == nullptr) {
            return;
        }

        const VulkanTexture *interfaceTexture = static_cast<const VulkanTexture *>(texture);
        VkDescriptorImageInfo imageInfo = {};
        imageInfo.imageLayout = toImageLayout(textureLayout);

        if (textureView != nullptr) {
            const VulkanTextureView *interfaceTextureView = static_cast<const VulkanTextureView *>(textureView);
            imageInfo.imageView = interfaceTextureView->vk;
        }
        else {
            imageInfo.imageView = (interfaceTexture != nullptr) ? interfaceTexture->imageView : VK_NULL_HANDLE;
        }

        setDescriptor(descriptorIndex, nullptr, &imageInfo, nullptr, nullptr);
    }

    void VulkanDescriptorSet::setSampler(uint32_t descriptorIndex, const RenderSampler *sampler) {
        if (sampler == nullptr) {
            return;
        }

        const VulkanSampler *interfaceSampler = static_cast<const VulkanSampler *>(sampler);
        VkDescriptorImageInfo imageInfo = {};
        imageInfo.sampler = interfaceSampler->vk;
        setDescriptor(descriptorIndex, nullptr, &imageInfo, nullptr, nullptr);
    }

    void VulkanDescriptorSet::setAccelerationStructure(uint32_t descriptorIndex, const RenderAccelerationStructure *accelerationStructure) {
        if (accelerationStructure == nullptr) {
            return;
        }

        const VulkanAccelerationStructure *interfaceAccelerationStructure = static_cast<const VulkanAccelerationStructure *>(accelerationStructure);
        VkWriteDescriptorSetAccelerationStructureKHR setAccelerationStructure = {};
        setAccelerationStructure.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR;
        setAccelerationStructure.pAccelerationStructures = &interfaceAccelerationStructure->vk;
        setAccelerationStructure.accelerationStructureCount = 1;
        setDescriptor(descriptorIndex, nullptr, nullptr, nullptr, &setAccelerationStructure);
    }

    void VulkanDescriptorSet::setDescriptor(uint32_t descriptorIndex, const VkDescriptorBufferInfo *bufferInfo, const VkDescriptorImageInfo *imageInfo, const VkBufferView *texelBufferView, void *pNext) {
        assert(descriptorIndex < setLayout->descriptorBindingIndices.size());

        const uint32_t indexBase = setLayout->descriptorIndexBases[descriptorIndex];
        const uint32_t bindingIndex = setLayout->descriptorBindingIndices[descriptorIndex];
        const VkDescriptorSetLayoutBinding &setLayoutBinding = setLayout->setBindings[bindingIndex];
        VkWriteDescriptorSet writeDescriptor = {};
        writeDescriptor.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptor.pNext = pNext;
        writeDescriptor.dstSet = vk;
        writeDescriptor.dstBinding = setLayoutBinding.binding;
        writeDescriptor.dstArrayElement = descriptorIndex - indexBase;
        writeDescriptor.descriptorCount = 1;
        writeDescriptor.descriptorType = setLayoutBinding.descriptorType;
        writeDescriptor.pBufferInfo = bufferInfo;
        writeDescriptor.pImageInfo = imageInfo;
        writeDescriptor.pTexelBufferView = texelBufferView;

        VkCallScope vk_scope("vkUpdateDescriptorSets");
        vkUpdateDescriptorSets(device->vk, 1, &writeDescriptor, 0, nullptr);
    }

    VkDescriptorPool VulkanDescriptorSet::createDescriptorPool(VulkanDevice *device, const std::unordered_map<VkDescriptorType, uint32_t> &typeCounts, bool lastRangeIsBoundless) {
        thread_local std::vector<VkDescriptorPoolSize> poolSizes;
        poolSizes.clear();

        VkDescriptorPool descriptorPool;
        for (auto it : typeCounts) {
            VkDescriptorPoolSize poolSize = {};
            poolSize.type = it.first;
            poolSize.descriptorCount = it.second;
            poolSizes.emplace_back(poolSize);
        }

        VkDescriptorPoolCreateInfo poolInfo = {};
        poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        poolInfo.maxSets = 1;
        poolInfo.pPoolSizes = !poolSizes.empty() ? poolSizes.data() : nullptr;
        poolInfo.poolSizeCount = uint32_t(poolSizes.size());

        if (lastRangeIsBoundless) {
            poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
        }

        VkResult res = vkCreateDescriptorPool(device->vk, &poolInfo, nullptr, &descriptorPool);
        if (res == VK_SUCCESS) {
            return descriptorPool;
        }
        else {
            logVulkanDiagnostic("vkCreateDescriptorPool failed: res=0x%X uab=%d poolSizes=%u",
                                res, lastRangeIsBoundless ? 1 : 0, uint32_t(poolSizes.size()));
            logVulkanDiagnostic("vkCreateDescriptorPool failed with error code 0x%X.", res);
            return VK_NULL_HANDLE;
        }
    }

    // VulkanSwapChain

#   if defined(__PROSPERO__)
    // The PS5's display, as PS5_VulkanTemplate's base/VulkanSwapChain.cpp and
    // TheSimpsonsGame-PS5-Builder's vulkan_display_prospero.cpp find it on
    // PS5_Mesa's VideoOut: a mode of the size asked (the display's own 3840x2160
    // when none is), the one nearest 60 Hz, on a plane that shows it whole.
    // The chosen size goes back into window.
    static bool createProsperoDisplaySurface(VkInstance instance, VkPhysicalDevice physicalDevice,
            RenderWindow &window, VkSurfaceKHR *surface) {
        const uint32_t wantWidth = window.width ? window.width : 3840;
        const uint32_t wantHeight = window.height ? window.height : 2160;
        uint32_t displayCount = 0;
        vkGetPhysicalDeviceDisplayPropertiesKHR(physicalDevice, &displayCount, nullptr);
        std::vector<VkDisplayPropertiesKHR> displays(displayCount);
        vkGetPhysicalDeviceDisplayPropertiesKHR(physicalDevice, &displayCount, displays.data());
        displays.resize(displayCount);
        uint32_t planeCount = 0;
        vkGetPhysicalDeviceDisplayPlanePropertiesKHR(physicalDevice, &planeCount, nullptr);
        std::vector<VkDisplayPlanePropertiesKHR> planes(planeCount);
        vkGetPhysicalDeviceDisplayPlanePropertiesKHR(physicalDevice, &planeCount, planes.data());
        planes.resize(planeCount);
        if (displays.empty() || planes.empty()) {
            fprintf(stderr, "PS5: the driver reports %u displays and %u planes.\n", displayCount, planeCount);
            return false;
        }

        VkDisplayKHR display = VK_NULL_HANDLE;
        VkDisplayModePropertiesKHR mode = {};
        uint32_t bestDistance = UINT32_MAX;
        for (const VkDisplayPropertiesKHR &properties : displays) {
            uint32_t modeCount = 0;
            vkGetDisplayModePropertiesKHR(physicalDevice, properties.display, &modeCount, nullptr);
            std::vector<VkDisplayModePropertiesKHR> modes(modeCount);
            vkGetDisplayModePropertiesKHR(physicalDevice, properties.display, &modeCount, modes.data());
            modes.resize(modeCount);
            for (const VkDisplayModePropertiesKHR &candidate : modes) {
                const VkDisplayModeParametersKHR &p = candidate.parameters;
                if ((p.visibleRegion.width != wantWidth) || (p.visibleRegion.height != wantHeight)) {
                    continue;
                }
                const uint32_t distance = (p.refreshRate > 60000) ? (p.refreshRate - 60000) : (60000 - p.refreshRate);
                if (distance < bestDistance) {
                    bestDistance = distance;
                    display = properties.display;
                    mode = candidate;
                }
            }
        }
        if (display == VK_NULL_HANDLE) {
            fprintf(stderr, "PS5: no %ux%u display mode.\n", wantWidth, wantHeight);
            return false;
        }

        for (uint32_t planeIndex = 0; planeIndex < planeCount; planeIndex++) {
            if ((planes[planeIndex].currentDisplay != VK_NULL_HANDLE) && (planes[planeIndex].currentDisplay != display)) {
                continue;
            }
            uint32_t supportedCount = 0;
            vkGetDisplayPlaneSupportedDisplaysKHR(physicalDevice, planeIndex, &supportedCount, nullptr);
            std::vector<VkDisplayKHR> supported(supportedCount);
            vkGetDisplayPlaneSupportedDisplaysKHR(physicalDevice, planeIndex, &supportedCount, supported.data());
            supported.resize(supportedCount);
            if (std::find(supported.begin(), supported.end(), display) == supported.end()) {
                continue;
            }
            VkDisplayPlaneCapabilitiesKHR capabilities = {};
            vkGetDisplayPlaneCapabilitiesKHR(physicalDevice, mode.displayMode, planeIndex, &capabilities);
            VkDisplayPlaneAlphaFlagBitsKHR alpha = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR;
            if (!(capabilities.supportedAlpha & alpha)) {
                if (capabilities.supportedAlpha & VK_DISPLAY_PLANE_ALPHA_GLOBAL_BIT_KHR) {
                    alpha = VK_DISPLAY_PLANE_ALPHA_GLOBAL_BIT_KHR;
                }
                else if (capabilities.supportedAlpha & VK_DISPLAY_PLANE_ALPHA_PER_PIXEL_BIT_KHR) {
                    alpha = VK_DISPLAY_PLANE_ALPHA_PER_PIXEL_BIT_KHR;
                }
                else if (capabilities.supportedAlpha & VK_DISPLAY_PLANE_ALPHA_PER_PIXEL_PREMULTIPLIED_BIT_KHR) {
                    alpha = VK_DISPLAY_PLANE_ALPHA_PER_PIXEL_PREMULTIPLIED_BIT_KHR;
                }
            }
            VkDisplaySurfaceCreateInfoKHR createInfo = {};
            createInfo.sType = VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR;
            createInfo.displayMode = mode.displayMode;
            createInfo.planeIndex = planeIndex;
            createInfo.planeStackIndex = planes[planeIndex].currentStackIndex;
            createInfo.transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
            createInfo.globalAlpha = 1.0f;
            createInfo.alphaMode = alpha;
            createInfo.imageExtent = mode.parameters.visibleRegion;
            const VkResult res = vkCreateDisplayPlaneSurfaceKHR(instance, &createInfo, nullptr, surface);
            if (res != VK_SUCCESS) {
                logVulkanDiagnostic("vkCreateDisplayPlaneSurfaceKHR failed with error code 0x%X.", res);
                return false;
            }
            window.width = mode.parameters.visibleRegion.width;
            window.height = mode.parameters.visibleRegion.height;
            fprintf(stderr, "PS5: display surface %ux%u at %u mHz, plane %u.\n", window.width, window.height,
                mode.parameters.refreshRate, planeIndex);
            return true;
        }
        fprintf(stderr, "PS5: no plane shows the %ux%u mode.\n", wantWidth, wantHeight);
        return false;
    }
#   endif

    VulkanSwapChain::VulkanSwapChain(VulkanCommandQueue *commandQueue, const RenderSwapChainDesc &desc) {
        assert(commandQueue != nullptr);
        assert(desc.textureCount > 0);

        this->commandQueue = commandQueue;
        this->desc = desc;

        VkResult res;

#   ifdef _WIN64
        assert(desc.renderWindow != 0);
        VkWin32SurfaceCreateInfoKHR surfaceCreateInfo = {};
        surfaceCreateInfo.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
        surfaceCreateInfo.hwnd = HWND(desc.renderWindow);
        surfaceCreateInfo.hinstance = GetModuleHandle(nullptr);

        VulkanInterface *renderInterface = commandQueue->device->renderInterface;
        res = vkCreateWin32SurfaceKHR(renderInterface->instance, &surfaceCreateInfo, nullptr, &surface);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkCreateWin32SurfaceKHR failed with error code 0x%X.", res);
            return;
        }
#   elif defined(__PROSPERO__)
        VulkanInterface *renderInterface = commandQueue->device->renderInterface;
        if (!createProsperoDisplaySurface(renderInterface->instance, commandQueue->device->physicalDevice,
                this->desc.renderWindow, &surface)) {
            return;
        }
#   elif defined(PLUME_SDL_VULKAN_ENABLED)
        VulkanInterface *renderInterface = commandQueue->device->renderInterface;
        if (!SDL_Vulkan_CreateSurface(desc.renderWindow, renderInterface->instance, nullptr, &surface)) {
            logVulkanDiagnostic("SDL_Vulkan_CreateSurface failed with error %s.", SDL_GetError());
            return;
        }
#   elif defined(__ANDROID__)
        assert(desc.renderWindow != nullptr);
        VkAndroidSurfaceCreateInfoKHR surfaceCreateInfo = {};
        surfaceCreateInfo.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
        surfaceCreateInfo.window = desc.renderWindow;

        VulkanInterface *renderInterface = commandQueue->device->renderInterface;
        res = vkCreateAndroidSurfaceKHR(renderInterface->instance, &surfaceCreateInfo, nullptr, &surface);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkCreateAndroidSurfaceKHR failed with error code 0x%X.", res);
            return;
        }
#   elif defined(__linux__)
        assert(desc.renderWindow.display != 0);
        assert(desc.renderWindow.window != 0);
        VkXlibSurfaceCreateInfoKHR surfaceCreateInfo = {};
        surfaceCreateInfo.sType = VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR;
        surfaceCreateInfo.dpy = desc.renderWindow.display;
        surfaceCreateInfo.window = desc.renderWindow.window;

        VulkanInterface *renderInterface = commandQueue->device->renderInterface;
        res = vkCreateXlibSurfaceKHR(renderInterface->instance, &surfaceCreateInfo, nullptr, &surface);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkCreateXlibSurfaceKHR failed with error code 0x%X.", res);
            return;
        }
#   elif defined(__APPLE__)
        assert(desc.renderWindow.window != 0);
        assert(desc.renderWindow.view != 0);
        // Creates a wrapper around the window for storing and fetching sizes.
        this->windowWrapper = std::make_unique<CocoaWindow>(desc.renderWindow.window);
        
        VkMetalSurfaceCreateInfoEXT surfaceCreateInfo = {};
        surfaceCreateInfo.sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT;
        surfaceCreateInfo.pLayer = desc.renderWindow.view;

        VulkanInterface *renderInterface = commandQueue->device->renderInterface;
        res = vkCreateMetalSurfaceEXT(renderInterface->instance, &surfaceCreateInfo, nullptr, &surface);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkCreateMetalSurfaceEXT failed with error code 0x%X.", res);
            return;
        }
#   endif

        VkBool32 presentSupported = false;
        VkPhysicalDevice physicalDevice = commandQueue->device->physicalDevice;
        res = vkGetPhysicalDeviceSurfaceSupportKHR(physicalDevice, commandQueue->familyIndex, surface, &presentSupported);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkGetPhysicalDeviceSurfaceSupportKHR failed with error code 0x%X.", res);
            return;
        }

        if (!presentSupported) {
            logVulkanDiagnostic("Command queue does not support present.");
            return;
        }

        VkSurfaceCapabilitiesKHR surfaceCapabilities = {};
        res = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physicalDevice, surface, &surfaceCapabilities);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkGetPhysicalDeviceSurfaceCapabilitiesKHR failed with error code 0x%X.", res);
            return;
        }

        // Pick an alpha compositing mode
        if (surfaceCapabilities.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) {
            pickedAlphaFlag = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        }
        else if (surfaceCapabilities.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) {
            pickedAlphaFlag = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
        }
        else {
            logVulkanDiagnostic("No known supported alpha compositing mode");
            return;
        }

        // In Vulkan, maxImageCount == 0 means no upper limit (do NOT clamp it down to minImageCount!).
        surfaceMinImageCount = surfaceCapabilities.minImageCount;
        surfaceMaxImageCount = surfaceCapabilities.maxImageCount;
        const uint32_t effectiveMaxImages = surfaceCapabilities.maxImageCount > 0
            ? std::max(surfaceCapabilities.minImageCount, surfaceCapabilities.maxImageCount)
            : std::max(desc.textureCount, surfaceCapabilities.minImageCount);
        desiredImageCount = desc.textureCount;
        this->desc.textureCount = std::clamp(desc.textureCount, surfaceCapabilities.minImageCount, effectiveMaxImages);

        uint32_t surfaceFormatCount = 0;
        res = vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, surface, &surfaceFormatCount, nullptr);
        if (res != VK_SUCCESS || surfaceFormatCount == 0) {
            logVulkanDiagnostic("vkGetPhysicalDeviceSurfaceFormatsKHR failed: res=0x%X count=%u.", res, surfaceFormatCount);
            return;
        }

        std::vector<VkSurfaceFormatKHR> surfaceFormats(surfaceFormatCount);
        res = vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, surface, &surfaceFormatCount, surfaceFormats.data());
        if (res != VK_SUCCESS || surfaceFormatCount == 0) {
            logVulkanDiagnostic("vkGetPhysicalDeviceSurfaceFormatsKHR(data) failed: res=0x%X count=%u.", res, surfaceFormatCount);
            return;
        }
        surfaceFormats.resize(surfaceFormatCount);

        uint32_t presentModeCount = 0;
        res = vkGetPhysicalDeviceSurfacePresentModesKHR(physicalDevice, surface, &presentModeCount, nullptr);
        if (res != VK_SUCCESS || presentModeCount == 0) {
            logVulkanDiagnostic("vkGetPhysicalDeviceSurfacePresentModesKHR failed: res=0x%X count=%u.", res, presentModeCount);
            return;
        }

        std::vector<VkPresentModeKHR> presentModes(presentModeCount);
        res = vkGetPhysicalDeviceSurfacePresentModesKHR(physicalDevice, surface, &presentModeCount, presentModes.data());
        if (res != VK_SUCCESS || presentModeCount == 0) {
            logVulkanDiagnostic("vkGetPhysicalDeviceSurfacePresentModesKHR(data) failed: res=0x%X count=%u.", res, presentModeCount);
            return;
        }
        presentModes.resize(presentModeCount);
        immediatePresentModeSupported = std::find(presentModes.begin(), presentModes.end(), VK_PRESENT_MODE_IMMEDIATE_KHR) != presentModes.end();
        mailboxPresentModeSupported = std::find(presentModes.begin(), presentModes.end(), VK_PRESENT_MODE_MAILBOX_KHR) != presentModes.end();

        // Check if the format we requested is part of the supported surface formats.
        std::vector<VkSurfaceFormatKHR> compatibleSurfaceFormats;
        VkFormat requestedFormat = toVk(desc.format);
        for (uint32_t i = 0; i < surfaceFormatCount; i++) {
            if (surfaceFormats[i].format == requestedFormat) {
                compatibleSurfaceFormats.emplace_back(surfaceFormats[i]);
            }
        }

        // Android SurfaceFlinger commonly exposes R8G8B8A8_UNORM instead of B8G8R8A8_UNORM.
        if (compatibleSurfaceFormats.empty()) {
            static const VkFormat fallbackOrder[] = {
                VK_FORMAT_R8G8B8A8_UNORM,
                VK_FORMAT_B8G8R8A8_UNORM,
                VK_FORMAT_R8G8B8A8_SRGB,
                VK_FORMAT_B8G8R8A8_SRGB,
            };
            for (VkFormat candidate : fallbackOrder) {
                for (uint32_t i = 0; i < surfaceFormatCount; i++) {
                    if (surfaceFormats[i].format == candidate) {
                        compatibleSurfaceFormats.emplace_back(surfaceFormats[i]);
                    }
                }
                if (!compatibleSurfaceFormats.empty()) {
                    break;
                }
            }
        }

        if (compatibleSurfaceFormats.empty() && !surfaceFormats.empty()) {
            compatibleSurfaceFormats.emplace_back(surfaceFormats[0]);
        }

        if (compatibleSurfaceFormats.empty()) {
            logVulkanDiagnostic("No compatible surface formats were found.");
            return;
        }

        // Pick the preferred color space, if not available, pick whatever first shows up on the list.
        for (const VkSurfaceFormatKHR &surfaceFormat : compatibleSurfaceFormats) {
            if (surfaceFormat.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                pickedSurfaceFormat = surfaceFormat;
                break;
            }
        }

        if (pickedSurfaceFormat.format == VK_FORMAT_UNDEFINED) {
            pickedSurfaceFormat = compatibleSurfaceFormats[0];
        }

        const RenderFormat resolvedFormat = fromVk(pickedSurfaceFormat.format);
        if (resolvedFormat != RenderFormat::UNKNOWN) {
            this->desc.format = resolvedFormat;
        }

        // Sets the required presentation mode.
        setVsyncEnabled(true);

        // Pick an alpha compositing mode, prefer opaque over inherit.
        if (surfaceCapabilities.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) {
            pickedAlphaFlag = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        }
        else if (surfaceCapabilities.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) {
            pickedAlphaFlag = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
        }
        else {
            logVulkanDiagnostic("No supported alpha compositing mode was found.");
            return;
        }

        // Parent command queue should track this swap chain.
        commandQueue->swapChains.insert(this);
    }

    VulkanSwapChain::~VulkanSwapChain() {
        releaseImageViews();
        releaseSwapChain();

        if (surface != VK_NULL_HANDLE) {
            VulkanInterface *renderInterface = commandQueue->device->renderInterface;
            vkDestroySurfaceKHR(renderInterface->instance, surface, nullptr);
        }

        // Remove tracking from the parent command queue.
        commandQueue->swapChains.erase(this);
    }

    bool VulkanSwapChain::present(uint32_t textureIndex, RenderCommandSemaphore **waitSemaphores, uint32_t waitSemaphoreCount) {
        thread_local std::vector<VkSemaphore> waitSemaphoresVector;
        waitSemaphoresVector.clear();
        for (uint32_t i = 0; i < waitSemaphoreCount; i++) {
            VulkanCommandSemaphore *interfaceSemaphore = (VulkanCommandSemaphore *)(waitSemaphores[i]);
            waitSemaphoresVector.emplace_back(interfaceSemaphore->vk);
        }

        VkPresentInfoKHR presentInfo = {};
        presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        presentInfo.pSwapchains = &vk;
        presentInfo.swapchainCount = 1;
        presentInfo.pImageIndices = &textureIndex;
        presentInfo.pWaitSemaphores = !waitSemaphoresVector.empty() ? waitSemaphoresVector.data() : nullptr;
        presentInfo.waitSemaphoreCount = uint32_t(waitSemaphoresVector.size());

        VkPresentIdKHR presentId = {};
        if (desc.enablePresentWait) {
            assert(commandQueue->device->capabilities.presentWait && "Present wait must be supported by the RenderDevice.");

            currentPresentId++;
            presentId.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR;
            presentId.pPresentIds = &currentPresentId;
            presentId.swapchainCount = 1;
            presentInfo.pNext = &presentId;
        }
        
        VkResult res;
        {
            const std::scoped_lock queueLock(*commandQueue->queue->mutex);
            res = vkQueuePresentKHR(commandQueue->queue->vk, &presentInfo);
        }
        lastPresentResult = res;

#if defined(__APPLE__)
        // Under MoltenVK, VK_SUBOPTIMAL_KHR does not result in a valid state for rendering. We intentionally
        // only check for this error during present to avoid having to synchronize manually against the semaphore
        // signalled by vkAcquireNextImageKHR.
        if (res != VK_SUCCESS) {
#else
        if ((res != VK_SUCCESS) && (res != VK_SUBOPTIMAL_KHR)) {
#endif
            return false;
        }

        return true;
    }

    void VulkanSwapChain::wait() {
        assert(desc.enablePresentWait && "Present wait should've been explicitly enabled during swap chain creation before using the wait function.");

        if (currentPresentId >= desc.maxFrameLatency && vkWaitForPresentKHR != nullptr) {
            constexpr uint64_t waitTimeout = 100000000;
            vkWaitForPresentKHR(commandQueue->device->vk, vk, currentPresentId - (desc.maxFrameLatency - 1), waitTimeout);
        }
    }

    bool VulkanSwapChain::resize() {
        getWindowSize(width, height);

        // Don't recreate the swap chain at all if the window doesn't have a valid size.
        if ((width == 0) || (height == 0)) {
            return false;
        }

        // Destroy any image view references to the current swap chain.
        releaseImageViews();

        // Query surface capabilities to get the valid extent bounds.
        VkSurfaceCapabilitiesKHR surfaceCapabilities = {};
        VkResult capsRes = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(commandQueue->device->physicalDevice, surface, &surfaceCapabilities);
        if (capsRes != VK_SUCCESS) {
            logVulkanDiagnostic("vkGetPhysicalDeviceSurfaceCapabilitiesKHR(resize) failed with error code 0x%X.", capsRes);
            return false;
        }

        // Match surfaceCapabilities.currentTransform on Android for 0/90/180/270 rotations so
        // SurfaceFlinger skips its per-frame full-screen GPU rotation blit (pre-rotation).
        // `width`/`height` remain logical landscape dimensions; only imageExtent & textures[]
        // use the swapped physical dimensions for 90/270.
        VkSurfaceTransformFlagBitsKHR desiredTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
#if defined(__ANDROID__)
        const VkSurfaceTransformFlagBitsKHR ct = surfaceCapabilities.currentTransform;
        const bool ctSupported = (surfaceCapabilities.supportedTransforms & ct) != 0;
        if (ctSupported &&
            (ct == VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR ||
             ct == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR ||
             ct == VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR ||
             ct == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR)) {
            desiredTransform = ct;
        } else if ((surfaceCapabilities.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) == 0) {
            desiredTransform = ct;
        }
#else
        desiredTransform = (surfaceCapabilities.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
            ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
            : surfaceCapabilities.currentTransform;
#endif
        const bool swapExtents =
            (desiredTransform == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR) ||
            (desiredTransform == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR);
        uint32_t physWidth = swapExtents ? height : width;
        uint32_t physHeight = swapExtents ? width : height;
        physWidth = std::clamp(physWidth, surfaceCapabilities.minImageExtent.width, surfaceCapabilities.maxImageExtent.width);
        physHeight = std::clamp(physHeight, surfaceCapabilities.minImageExtent.height, surfaceCapabilities.maxImageExtent.height);
        width = swapExtents ? physHeight : physWidth;
        height = swapExtents ? physWidth : physHeight;

        surfaceMinImageCount = surfaceCapabilities.minImageCount;
        surfaceMaxImageCount = surfaceCapabilities.maxImageCount;
        const uint32_t reqImages = desiredImageCount > 0 ? desiredImageCount : desc.textureCount;
        const uint32_t effectiveMaxImages = surfaceCapabilities.maxImageCount > 0
            ? std::max(surfaceCapabilities.minImageCount, surfaceCapabilities.maxImageCount)
            : std::max(reqImages, surfaceCapabilities.minImageCount);
        desc.textureCount = std::clamp(reqImages, surfaceCapabilities.minImageCount, effectiveMaxImages);

        createInfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        createInfo.surface = surface;
        createInfo.minImageCount = desc.textureCount;
        createInfo.imageFormat = pickedSurfaceFormat.format;
        createInfo.imageColorSpace = pickedSurfaceFormat.colorSpace;
        createInfo.imageExtent.width = physWidth;
        createInfo.imageExtent.height = physHeight;
        createInfo.imageArrayLayers = 1;
        createInfo.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (surfaceCapabilities.supportedUsageFlags & VK_IMAGE_USAGE_SAMPLED_BIT) {
            createInfo.imageUsage |= VK_IMAGE_USAGE_SAMPLED_BIT;
        }
        createInfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        createInfo.preTransform = desiredTransform;
        currentPreTransform = createInfo.preTransform;
        createInfo.compositeAlpha = pickedAlphaFlag;
        createInfo.presentMode = requiredPresentMode;
        createInfo.clipped = VK_TRUE;
        createInfo.oldSwapchain = vk;

        // WoS port: PowerVR/Vulkan 1.1 drivers may return nullptr for vkGetBufferDeviceAddress
        // if volk only loaded core 1.2 tables. Also null-check vkCreateSwapchainKHR /
        // vkGetPhysicalDeviceSurfaceCapabilitiesKHR before calling.
        if (vkCreateSwapchainKHR == nullptr || vkGetSwapchainImagesKHR == nullptr) {
            logVulkanDiagnostic("Vulkan swapchain extension functions missing.");
            return false;
        }
        VkResult res = vkCreateSwapchainKHR(commandQueue->device->vk, &createInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            const char *errName =
                res == VK_ERROR_SURFACE_LOST_KHR ? "VK_ERROR_SURFACE_LOST_KHR" :
                res == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR ? "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR" :
                res == VK_ERROR_OUT_OF_DATE_KHR ? "VK_ERROR_OUT_OF_DATE_KHR" :
                res == VK_ERROR_DEVICE_LOST ? "VK_ERROR_DEVICE_LOST" :
                "VK_ERROR";
            logVulkanDiagnostic("vkCreateSwapchainKHR failed: %s (0x%X).", errName, res);
            if (res == VK_ERROR_SURFACE_LOST_KHR && createInfo.oldSwapchain != VK_NULL_HANDLE) {
                vkDestroySwapchainKHR(commandQueue->device->vk, createInfo.oldSwapchain, nullptr);
                vk = VK_NULL_HANDLE;
            }
            return false;
        }

        // Store the chosen present mode to identify later whether the swapchain needs to be recreated.
        if (createdPresentMode != requiredPresentMode) {
            const char *modeName =
                requiredPresentMode == VK_PRESENT_MODE_IMMEDIATE_KHR ? "IMMEDIATE" :
                requiredPresentMode == VK_PRESENT_MODE_MAILBOX_KHR   ? "MAILBOX" :
                requiredPresentMode == VK_PRESENT_MODE_FIFO_KHR      ? "FIFO" :
                                                                       "OTHER";
            logVulkanDiagnostic("Swapchain present mode: %s (immediate=%d mailbox=%d)",
                                modeName, immediatePresentModeSupported ? 1 : 0,
                                mailboxPresentModeSupported ? 1 : 0);
        }
        createdPresentMode = requiredPresentMode;
        createdImageCount = desc.textureCount;
        logVulkanDiagnostic("Swapchain ready: %ux%u images=%u (req=%u min=%u max=%u) preTransform=0x%X currentTransform=0x%X",
                            width, height, createdImageCount, reqImages,
                            surfaceCapabilities.minImageCount, surfaceCapabilities.maxImageCount,
                            static_cast<uint32_t>(createInfo.preTransform),
                            static_cast<uint32_t>(surfaceCapabilities.currentTransform));

        // Reset present counter.
        presentCount = 1;

        if (createInfo.oldSwapchain != VK_NULL_HANDLE) {
            vkDestroySwapchainKHR(commandQueue->device->vk, createInfo.oldSwapchain, nullptr);
        }

        uint32_t retrievedImageCount = 0;
        vkGetSwapchainImagesKHR(commandQueue->device->vk, vk, &retrievedImageCount, nullptr);
        if (retrievedImageCount < desc.textureCount) {
            releaseSwapChain();
            logVulkanDiagnostic("Image count differs from the texture count.");
            return false;
        }

        desc.textureCount = retrievedImageCount;

        std::vector<VkImage> images(desc.textureCount);
        res = vkGetSwapchainImagesKHR(commandQueue->device->vk, vk, &desc.textureCount, images.data());
        if (res != VK_SUCCESS) {
            releaseSwapChain();
            logVulkanDiagnostic("vkGetSwapchainImagesKHR failed with error code 0x%X.", res);
            return false;
        }

        // Assign the swap chain images to the buffer resources.
        textures.resize(desc.textureCount);

        for (uint32_t i = 0; i < desc.textureCount; i++) {
            textures[i] = VulkanTexture(commandQueue->device, images[i]);
            textures[i].desc.dimension = RenderTextureDimension::TEXTURE_2D;
            textures[i].desc.format = desc.format;
            textures[i].desc.width = physWidth;
            textures[i].desc.height = physHeight;
            textures[i].desc.depth = 1;
            textures[i].desc.mipLevels = 1;
            textures[i].desc.arraySize = 1;
            textures[i].desc.flags = RenderTextureFlag::RENDER_TARGET;
            textures[i].fillSubresourceRange();
            textures[i].createImageView(pickedSurfaceFormat.format);
        }

        return true;
    }

    bool VulkanSwapChain::needsResize() const {
        uint32_t windowWidth, windowHeight;
        getWindowSize(windowWidth, windowHeight);
        const uint32_t effectiveMax = surfaceMaxImageCount > 0
            ? std::max(surfaceMinImageCount, surfaceMaxImageCount)
            : std::max(desiredImageCount, surfaceMinImageCount);
        const uint32_t targetImages = (desiredImageCount > 0 && surfaceMinImageCount > 0)
            ? std::clamp(desiredImageCount, surfaceMinImageCount, effectiveMax)
            : desc.textureCount;
        return (vk == VK_NULL_HANDLE) || (windowWidth != width) || (windowHeight != height) ||
               (requiredPresentMode != createdPresentMode) ||
               (createdImageCount > 0 && targetImages != createdImageCount);
    }

    void VulkanSwapChain::setVsyncEnabled(bool vsyncEnabled) {
        lastVsyncEnabled = vsyncEnabled;
        // Prefer IMMEDIATE, then MAILBOX (non-blocking triple buffering, supported on many
        // Android Mali/Adreno drivers where IMMEDIATE is absent) when vsync is disabled.
        // Frame Generation forces FIFO for paced midpoint presentation.
        // needsResize() stays true until createdPresentMode matches requiredPresentMode.
        if (forceFifoPresentMode || vsyncEnabled) {
            requiredPresentMode = VK_PRESENT_MODE_FIFO_KHR;
        } else if (immediatePresentModeSupported) {
            requiredPresentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        } else if (mailboxPresentModeSupported) {
            requiredPresentMode = VK_PRESENT_MODE_MAILBOX_KHR;
        } else {
            requiredPresentMode = VK_PRESENT_MODE_FIFO_KHR;
        }
    }

    void VulkanSwapChain::setForceFifoPresentMode(bool forceFifo) {
        if (forceFifoPresentMode == forceFifo) {
            return;
        }
        forceFifoPresentMode = forceFifo;
        setVsyncEnabled(lastVsyncEnabled);
    }

    void VulkanSwapChain::setDesiredImageCount(uint32_t count) {
        desiredImageCount = count;
    }

    bool VulkanSwapChain::isVsyncEnabled() const {
        return createdPresentMode == VK_PRESENT_MODE_FIFO_KHR;
    }

    uint32_t VulkanSwapChain::getWidth() const {
        return width;
    }

    uint32_t VulkanSwapChain::getHeight() const {
        return height;
    }

    RenderTexture *VulkanSwapChain::getTexture(uint32_t textureIndex) {
        return &textures[textureIndex];
    }

    uint32_t VulkanSwapChain::getTextureCount() const {
        return desc.textureCount;
    }

    RenderWindow VulkanSwapChain::getWindow() const {
        return desc.renderWindow;
    }

    bool VulkanSwapChain::isEmpty() const {
        return (vk == VK_NULL_HANDLE) || (width == 0) || (height == 0);
    }

    uint32_t VulkanSwapChain::getRefreshRate() const {
        VkRefreshCycleDurationGOOGLE refreshCycle = {};
        VkResult res = vkGetRefreshCycleDurationGOOGLE(commandQueue->device->vk, vk, &refreshCycle);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkGetRefreshCycleDurationGOOGLE failed with error code 0x%X.", res);
            return 0;
        }

        return std::lround(1000000000.0 / refreshCycle.refreshDuration);
    }

    void VulkanSwapChain::getWindowSize(uint32_t &dstWidth, uint32_t &dstHeight) const {
#   if defined(_WIN64)
        RECT rect;
        GetClientRect(desc.renderWindow, &rect);
        dstWidth = rect.right - rect.left;
        dstHeight = rect.bottom - rect.top;
#   elif defined(__PROSPERO__)
        // The display mode the swap chain took (createProsperoDisplaySurface)
        dstWidth = desc.renderWindow.width;
        dstHeight = desc.renderWindow.height;
#   elif defined(PLUME_SDL_VULKAN_ENABLED)
        SDL_GetWindowSizeInPixels(desc.renderWindow, (int *)(&dstWidth), (int *)(&dstHeight));
#   elif defined(__ANDROID__)
        dstWidth = ANativeWindow_getWidth(desc.renderWindow);
        dstHeight = ANativeWindow_getHeight(desc.renderWindow);
#   elif defined(__linux__)
        XWindowAttributes attributes;
        XGetWindowAttributes(desc.renderWindow.display, desc.renderWindow.window, &attributes);
        // The attributes width and height members do not include the border.
        dstWidth = attributes.width;
        dstHeight = attributes.height;
#   elif defined(__APPLE__)
        CocoaWindowAttributes attributes;
        windowWrapper->getWindowAttributes(&attributes);
        dstWidth = attributes.width;
        dstHeight = attributes.height;
#   endif
    }

    bool VulkanSwapChain::acquireTexture(RenderCommandSemaphore *signalSemaphore, uint32_t *textureIndex) {
        assert(signalSemaphore != nullptr);

        VulkanCommandSemaphore *interfaceSemaphore = static_cast<VulkanCommandSemaphore *>(signalSemaphore);
        VkResult res = vkAcquireNextImageKHR(commandQueue->device->vk, vk, UINT64_MAX, interfaceSemaphore->vk, VK_NULL_HANDLE, textureIndex);
        lastAcquireResult = res;
        if ((res != VK_SUCCESS) && (res != VK_SUBOPTIMAL_KHR)) {
            return false;
        }

        return true;
    }

    void VulkanSwapChain::releaseSwapChain() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroySwapchainKHR(commandQueue->device->vk, vk, nullptr);
            vk = VK_NULL_HANDLE;
        }
    }

    void VulkanSwapChain::releaseImageViews() {
        for (VulkanTexture &texture : textures) {
            if (texture.imageView != VK_NULL_HANDLE) {
                vkDestroyImageView(commandQueue->device->vk, texture.imageView, nullptr);
                texture.imageView = VK_NULL_HANDLE;
            }
        }
    }

    // VulkanFramebuffer
    
    VulkanFramebuffer::VulkanFramebuffer(VulkanDevice *device, const RenderFramebufferDesc &desc) {
        assert(device != nullptr);

        this->device = device;
        depthAttachmentReadOnly = desc.depthAttachmentReadOnly;

        VkResult res;
        std::vector<VkAttachmentDescription> attachments;
        std::vector<VkAttachmentReference> colorReferences;
        std::vector<VkImageView> imageViews;
        VkAttachmentReference depthReference = {};
        for (uint32_t i = 0; i < desc.colorAttachmentsCount; i++) {
            const VulkanTexture *colorAttachment;
            VkImageView colorAttachmentImageView;
            RenderFormat colorAttachmentFormat;
            uint32_t colorMip = 0; // WoS port
            if (desc.colorAttachmentViews && desc.colorAttachmentViews[i]) {
                const VulkanTextureView* colorAttachmentView = static_cast<const VulkanTextureView *>(desc.colorAttachmentViews[i]);
                colorAttachment = colorAttachmentView->texture;
                colorAttachmentImageView = colorAttachmentView->vk;
                colorAttachmentFormat = colorAttachmentView->desc.format;
                colorMip = colorAttachmentView->desc.mipSlice; // WoS port
            } else {
                colorAttachment = static_cast<const VulkanTexture *>(desc.colorAttachments[i]);
                colorAttachmentImageView = colorAttachment->imageView;
                colorAttachmentFormat = colorAttachment->desc.format;
            }
            assert((colorAttachment->desc.flags & RenderTextureFlag::RENDER_TARGET) && "Color attachment must be a render target.");
            colorAttachments.emplace_back(colorAttachment);
            imageViews.emplace_back(colorAttachmentImageView);

            if (i == 0) {
                width = std::max<uint32_t>(1u, uint32_t(colorAttachment->desc.width) >> colorMip); // WoS port
                height = std::max<uint32_t>(1u, uint32_t(colorAttachment->desc.height) >> colorMip);
            }

            VkAttachmentReference reference = {};
            reference.attachment = uint32_t(attachments.size());
            reference.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            colorReferences.emplace_back(reference);

            VkAttachmentDescription attachment = {};
            attachment.format = toVk(colorAttachmentFormat);
            attachment.samples = VkSampleCountFlagBits(colorAttachment->desc.multisampling.sampleCount);
            attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            attachment.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            attachments.emplace_back(attachment);
        }

        if (desc.depthAttachment != nullptr || desc.depthAttachmentView != nullptr) {
            VkImageView depthAttachmentImageView;
            RenderTextureViewDesc depthAttachmentViewDesc;
            if (desc.depthAttachmentView != nullptr) {
                const VulkanTextureView* depthAttachmentView = static_cast<const VulkanTextureView *>(desc.depthAttachmentView);
                depthAttachment = depthAttachmentView->texture;
                depthAttachmentImageView = depthAttachmentView->vk;
                depthAttachmentViewDesc = depthAttachmentView->desc;
            } else {
                depthAttachment = static_cast<const VulkanTexture *>(desc.depthAttachment);
                depthAttachmentImageView = depthAttachment->imageView;
                depthAttachmentViewDesc.format = depthAttachment->desc.format;
                depthAttachmentViewDesc.dimension = RenderTextureDimensionToView(depthAttachment->desc.dimension);
            }
            if (RenderFormatIsDepth(depthAttachmentViewDesc.format) && RenderFormatIsStencil(depthAttachmentViewDesc.format)) {
                // Base image view is configured for sampling depth. For framebuffer attachment,
                // create a separate view configured for both depth and stencil.
                depthAttachmentView = std::make_unique<VulkanTextureView>(depthAttachment, depthAttachmentViewDesc);
                depthAttachmentImageView = depthAttachmentView->vk;
            }
            assert((depthAttachment->desc.flags & RenderTextureFlag::DEPTH_TARGET) && "Depth attachment must be a depth target.");
            imageViews.emplace_back(depthAttachmentImageView);

            if (desc.colorAttachmentsCount == 0) {
                width = std::max<uint32_t>(1u, uint32_t(depthAttachment->desc.width) >> depthAttachmentViewDesc.mipSlice); // WoS port
                height = std::max<uint32_t>(1u, uint32_t(depthAttachment->desc.height) >> depthAttachmentViewDesc.mipSlice);
            }

            depthReference.attachment = uint32_t(attachments.size());
            depthReference.layout = desc.depthAttachmentReadOnly ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

            // Upgrade the operations to NONE if supported. Fixes the following validation issue: https://github.com/KhronosGroup/Vulkan-ValidationLayers/issues/2349
            // We prefer to just ignore this potential hazard on older Vulkan versions as it just seems to be an edge case for some hardware.
            const bool preferNoneForReadOnly = desc.depthAttachmentReadOnly && device->loadStoreOpNoneSupported;
            VkAttachmentDescription attachment = {};
            attachment.format = toVk(depthAttachmentViewDesc.format);
            attachment.samples = VkSampleCountFlagBits(depthAttachment->desc.multisampling.sampleCount);
            attachment.loadOp = preferNoneForReadOnly ? VK_ATTACHMENT_LOAD_OP_NONE_EXT : VK_ATTACHMENT_LOAD_OP_LOAD;
            attachment.storeOp = preferNoneForReadOnly ? VK_ATTACHMENT_STORE_OP_NONE_EXT : VK_ATTACHMENT_STORE_OP_STORE;
            attachment.stencilLoadOp = attachment.loadOp;
            attachment.stencilStoreOp = attachment.storeOp;
            attachment.initialLayout = depthReference.layout;
            attachment.finalLayout = depthReference.layout;
            attachments.emplace_back(attachment);
        }

        VkSubpassDescription subpass = {};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.pColorAttachments = !colorReferences.empty() ? colorReferences.data() : nullptr;
        subpass.colorAttachmentCount = uint32_t(colorReferences.size());

        if (desc.depthAttachment != nullptr || desc.depthAttachmentView != nullptr) {
            subpass.pDepthStencilAttachment = &depthReference;
        }

        VkRenderPassCreateInfo passInfo = {};
        passInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        passInfo.pAttachments = attachments.data();
        passInfo.attachmentCount = uint32_t(attachments.size());
        passInfo.pSubpasses = &subpass;
        passInfo.subpassCount = 1;

        res = vkCreateRenderPass(device->vk, &passInfo, nullptr, &renderPass);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkCreateRenderPass failed with error code 0x%X.", res);
            return;
        }

        if (desc.discardInitialColor && !colorReferences.empty()) {
            std::vector<VkAttachmentDescription> discardAttachments = attachments;
            for (size_t i = 0; i < colorReferences.size() && i < discardAttachments.size(); i++) {
                discardAttachments[i].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            }
            VkRenderPassCreateInfo discardPassInfo = passInfo;
            discardPassInfo.pAttachments = discardAttachments.data();
            discardPassInfo.attachmentCount = uint32_t(discardAttachments.size());
            if (vkCreateRenderPass(device->vk, &discardPassInfo, nullptr, &discardRenderPass) != VK_SUCCESS) {
                discardRenderPass = VK_NULL_HANDLE;
            }
        }

        if ((colorReferences.size() == 1 && depthAttachment == nullptr) ||
            (colorReferences.empty() && depthAttachment != nullptr) ||
            (colorReferences.size() == 1 && depthAttachment != nullptr)) {
            std::vector<VkAttachmentDescription> clearAttachments = attachments;
            clearAttachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            if (colorReferences.size() == 1 && depthAttachment != nullptr) {
                clearAttachments[1].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                clearAttachments[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            } else if (depthAttachment != nullptr) {
                clearAttachments[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            }
            VkRenderPassCreateInfo clearPassInfo = passInfo;
            clearPassInfo.pAttachments = clearAttachments.data();
            clearPassInfo.attachmentCount = uint32_t(clearAttachments.size());
            if (vkCreateRenderPass(device->vk, &clearPassInfo, nullptr, &clearWholeRenderPass) != VK_SUCCESS) {
                clearWholeRenderPass = VK_NULL_HANDLE;
            }
        }
        
        VkFramebufferCreateInfo fbInfo = {};
        fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbInfo.renderPass = renderPass;
        fbInfo.pAttachments = imageViews.data();
        fbInfo.attachmentCount = uint32_t(imageViews.size());
        fbInfo.width = width;
        fbInfo.height = height;
        fbInfo.layers = 1;

        res = vkCreateFramebuffer(device->vk, &fbInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkCreateFramebuffer failed with error code 0x%X.", res);
            return;
        }
    }

    VulkanFramebuffer::~VulkanFramebuffer() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroyFramebuffer(device->vk, vk, nullptr);
        }

        if (discardRenderPass != VK_NULL_HANDLE) {
            vkDestroyRenderPass(device->vk, discardRenderPass, nullptr);
        }

        if (clearWholeRenderPass != VK_NULL_HANDLE) {
            vkDestroyRenderPass(device->vk, clearWholeRenderPass, nullptr);
        }

        if (renderPass != VK_NULL_HANDLE) {
            vkDestroyRenderPass(device->vk, renderPass, nullptr);
        }
    }

    uint32_t VulkanFramebuffer::getWidth() const {
        return width;
    }

    uint32_t VulkanFramebuffer::getHeight() const {
        return height;
    }

    bool VulkanFramebuffer::contains(const VulkanTexture *attachment) const {
        assert(attachment != nullptr);

        for (uint32_t i = 0; i < colorAttachments.size(); i++) {
            if (colorAttachments[i] == attachment) {
                return true;
            }
        }

        return (depthAttachment == attachment);
    }

    // VulkanQueryPool

    VulkanQueryPool::VulkanQueryPool(VulkanDevice *device, uint32_t queryCount) {
        assert(device != nullptr);
        assert(queryCount > 0);

        this->device = device;

        VkQueryPoolCreateInfo createInfo = {};
        createInfo.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        createInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
        createInfo.queryCount = queryCount;
        
        VkResult res = vkCreateQueryPool(device->vk, &createInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkCreateQueryPool failed with error code 0x%X.", res);
            return;
        }
        
        results.resize(queryCount);
    }

    VulkanQueryPool::~VulkanQueryPool() {
        vkDestroyQueryPool(device->vk, vk, nullptr);
    }

    void VulkanQueryPool::queryResults() {
	    VkResult res = vkGetQueryPoolResults(device->vk, vk, 0, uint32_t(results.size()), sizeof(uint64_t) * results.size(), results.data(), sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkGetQueryPoolResults failed with error code 0x%X.", res);
            return;
        }

        // Conversion sourced from Godot Engine's Vulkan Rendering Driver.
        auto mult64to128 = [](uint64_t u, uint64_t v, uint64_t &h, uint64_t &l) {
            uint64_t u1 = (u & 0xffffffff);
            uint64_t v1 = (v & 0xffffffff);
            uint64_t t = (u1 * v1);
            uint64_t w3 = (t & 0xffffffff);
            uint64_t k = (t >> 32);
    
            u >>= 32;
            t = (u * v1) + k;
            k = (t & 0xffffffff);
            uint64_t w1 = (t >> 32);
    
            v >>= 32;
            t = (u1 * v) + k;
            k = (t >> 32);
    
            h = (u * v) + w1 + k;
            l = (t << 32) + w3;
        };

        // Convert results to timestamps.
        constexpr uint64_t shift_bits = 16;
        double timestampPeriod = double(device->physicalDeviceProperties.limits.timestampPeriod);
        uint64_t h = 0, l = 0;
        for (uint64_t &result : results) {
            mult64to128(result, uint64_t(timestampPeriod * double(1 << shift_bits)), h, l);
            result = l;
            result >>= shift_bits;
            result |= h << (64 - shift_bits);
        }
    }

    const uint64_t *VulkanQueryPool::getResults() const {
        return results.data();
    }

    uint32_t VulkanQueryPool::getCount() const {
        return uint32_t(results.size());
    }

    // VulkanCommandList

    namespace {
    // WoS port (fix112): see VulkanCommandList::begin. 18,526 vkCmdSetViewport entries crashed
    // the Mali driver at 24 bytes each; the app records ~46 viewports a frame, so a 64-frame
    // pool lifetime caps the driver's record at a few thousand entries, far below the limit.
    constexpr uint64_t kMaliPoolRecreateEvery = 64;
    constexpr uint32_t kVendorArmMali = 0x13B5;
    }  // namespace

    bool VulkanCommandList::createPoolAndBuffer() {
        VkCommandPoolCreateInfo poolInfo = {};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.flags = 0;
        poolInfo.queueFamilyIndex = queue->device->queueFamilyIndices[toFamilyIndex(queue->type)];

        VkResult res = vkCreateCommandPool(queue->device->vk, &poolInfo, nullptr, &commandPool);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkCreateCommandPool failed with error code 0x%X.", res);
            commandPool = VK_NULL_HANDLE;
            return false;
        }

        VkCommandBufferAllocateInfo allocateInfo = {};
        allocateInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocateInfo.commandPool = commandPool;
        allocateInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocateInfo.commandBufferCount = 1;

        res = vkAllocateCommandBuffers(queue->device->vk, &allocateInfo, &vk);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkAllocateCommandBuffers failed with error code 0x%X.", res);
            vkDestroyCommandPool(queue->device->vk, commandPool, nullptr);
            commandPool = VK_NULL_HANDLE;
            vk = VK_NULL_HANDLE;
            return false;
        }
        return true;
    }

    VulkanCommandList::VulkanCommandList(VulkanCommandQueue *queue) {
        assert(queue != nullptr);

        this->queue = queue;
        createPoolAndBuffer();
    }

    VulkanCommandList::~VulkanCommandList() {
        if (vk != VK_NULL_HANDLE) {
            vkFreeCommandBuffers(queue->device->vk, commandPool, 1, &vk);
        }

        if (commandPool != VK_NULL_HANDLE) {
            vkDestroyCommandPool(queue->device->vk, commandPool, nullptr);
        }
    }

    void VulkanCommandList::begin() {
        // WoS port (fix112): the Mali-G720 driver (libGLES_mali.so, build 90214b78e0ca250d) keeps
        // a growable 24-byte-per-entry record for vkCmdSetViewport in the command pool. It is NOT
        // dropped by vkResetCommandPool(.., 0), so a long session walks off the end of it and
        // raises SIGSEGV/SEGV_ACCERR inside the driver with x2 = 0x485e (18,526) and
        // x10 - x0 = 0x6C8D0 (18526 * 24). Release the pool's resources on every reset and
        // recreate the pool + command buffer every kMaliPoolRecreateEvery resets; the previous
        // submission of this list has already been fenced by the frame ring at this point.
        const bool arm_mali = queue && queue->device &&
                              queue->device->physicalDeviceProperties.vendorID == kVendorArmMali;
        if (arm_mali && ++resetsSinceRecreate >= kMaliPoolRecreateEvery) {
            resetsSinceRecreate = 0;
            if (vk != VK_NULL_HANDLE) {
                VkCallScope vk_scope("vkFreeCommandBuffers(mali)");
                vkFreeCommandBuffers(queue->device->vk, commandPool, 1, &vk);
                vk = VK_NULL_HANDLE;
            }
            if (commandPool != VK_NULL_HANDLE) {
                VkCallScope vk_scope("vkDestroyCommandPool(mali)");
                vkDestroyCommandPool(queue->device->vk, commandPool, nullptr);
                commandPool = VK_NULL_HANDLE;
            }
            if (createPoolAndBuffer()) {
                if (poolRecreations++ == 0) {
                    fprintf(stderr, "[plume] ARM Mali: command pool recreated every %llu resets "
                                    "(driver viewport-record workaround)\n",
                            static_cast<unsigned long long>(kMaliPoolRecreateEvery));
                }
            } else {
                return;
            }
        }
        if (commandPool == VK_NULL_HANDLE || vk == VK_NULL_HANDLE) {
            if (!createPoolAndBuffer()) {
                logVulkanDiagnostic("VulkanCommandList::begin skipped: command pool/buffer is null.");
                return;
            }
        }
        const VkCommandPoolResetFlags resetFlags =
            arm_mali ? VK_COMMAND_POOL_RESET_RELEASE_RESOURCES_BIT : 0;
        {
            VkCallScope vk_scope("vkResetCommandPool");
            vkResetCommandPool(queue->device->vk, commandPool, resetFlags);
        }
        hasCachedViewport = false;
        hasCachedScissor = false;
        discardedFramebufferCount = 0;
        pendingDiscardFramebuffer = nullptr;

        VkCommandBufferBeginInfo beginInfo = {};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

        VkResult res;
        {
            VkCallScope vk_scope("vkBeginCommandBuffer");
            res = vkBeginCommandBuffer(vk, &beginInfo);
        }
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkBeginCommandBuffer failed with error code 0x%X.", res);
            return;
        }
    }

    void VulkanCommandList::end() {
        endActiveRenderPass();

        VkResult res;
        {
            VkCallScope vk_scope("vkEndCommandBuffer");
            res = vkEndCommandBuffer(vk);
        }
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkEndCommandBuffer failed with error code 0x%X.", res);
            return;
        }

        targetFramebuffer = nullptr;
        pendingDiscardFramebuffer = nullptr;
        activeComputePipelineLayout = nullptr;
        activeGraphicsPipelineLayout = nullptr;
        activeRaytracingPipelineLayout = nullptr;
    }

    static VkAccessFlags toTextureSrcAccessFlags(RenderTextureLayout layout) {
        switch (layout) {
        case RenderTextureLayout::GENERAL:
            return VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                   VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        case RenderTextureLayout::SHADER_READ:
            return VK_ACCESS_SHADER_READ_BIT;
        case RenderTextureLayout::COLOR_WRITE:
            return VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        case RenderTextureLayout::DEPTH_WRITE:
            return VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        case RenderTextureLayout::DEPTH_READ:
            return VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
        case RenderTextureLayout::COPY_SOURCE:
        case RenderTextureLayout::RESOLVE_SOURCE:
            return VK_ACCESS_TRANSFER_READ_BIT;
        case RenderTextureLayout::COPY_DEST:
        case RenderTextureLayout::RESOLVE_DEST:
            return VK_ACCESS_TRANSFER_WRITE_BIT;
        case RenderTextureLayout::PRESENT:
            return 0;
        default:
            return 0;
        }
    }

    static VkAccessFlags toTextureDstAccessFlags(RenderTextureLayout layout) {
        switch (layout) {
        case RenderTextureLayout::GENERAL:
            return VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                   VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        case RenderTextureLayout::SHADER_READ:
            return VK_ACCESS_SHADER_READ_BIT;
        case RenderTextureLayout::COLOR_WRITE:
            return VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        case RenderTextureLayout::DEPTH_WRITE:
            return VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        case RenderTextureLayout::DEPTH_READ:
            return VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
        case RenderTextureLayout::COPY_SOURCE:
        case RenderTextureLayout::RESOLVE_SOURCE:
            return VK_ACCESS_TRANSFER_READ_BIT;
        case RenderTextureLayout::COPY_DEST:
        case RenderTextureLayout::RESOLVE_DEST:
            return VK_ACCESS_TRANSFER_WRITE_BIT;
        case RenderTextureLayout::UNKNOWN:
        case RenderTextureLayout::PRESENT:
        default:
            return 0;
        }
    }

    static VkPipelineStageFlags toTextureStageFlags(RenderTextureLayout layout, RenderBarrierStages stages, bool geometryEnabled, bool rtEnabled) {
        switch (layout) {
        case RenderTextureLayout::UNKNOWN:
            return VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        case RenderTextureLayout::SHADER_READ: {
            VkPipelineStageFlags shaderStages = 0;
            if ((stages & RenderBarrierStage::GRAPHICS) || stages == RenderBarrierStage::NONE) {
                shaderStages |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
                if (geometryEnabled) {
                    shaderStages |= VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT;
                }
            }
            if (stages & RenderBarrierStage::COMPUTE) {
                shaderStages |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            }
            return shaderStages ? shaderStages : (VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        }
        case RenderTextureLayout::COLOR_WRITE:
            return VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        case RenderTextureLayout::DEPTH_WRITE:
        case RenderTextureLayout::DEPTH_READ:
            return VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        case RenderTextureLayout::COPY_SOURCE:
        case RenderTextureLayout::COPY_DEST:
        case RenderTextureLayout::RESOLVE_SOURCE:
        case RenderTextureLayout::RESOLVE_DEST:
            return VK_PIPELINE_STAGE_TRANSFER_BIT;
        case RenderTextureLayout::PRESENT:
            return VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
        case RenderTextureLayout::GENERAL:
        default:
            return toStageFlags(stages, geometryEnabled, rtEnabled) | VK_PIPELINE_STAGE_TRANSFER_BIT;
        }
    }

    void VulkanCommandList::barriers(RenderBarrierStages stages, const RenderBufferBarrier *bufferBarriers, uint32_t bufferBarriersCount, const RenderTextureBarrier *textureBarriers, uint32_t textureBarriersCount) {
        assert((bufferBarriersCount == 0) || (bufferBarriers != nullptr));
        assert((textureBarriersCount == 0) || (textureBarriers != nullptr));

        if ((bufferBarriersCount == 0) && (textureBarriersCount == 0)) {
            return;
        }

        endActiveRenderPass();

        const bool geometryEnabled = queue->device->capabilities.geometryShader;
        const bool rtEnabled = queue->device->capabilities.raytracing;
        VkPipelineStageFlags srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        VkPipelineStageFlags dstStageMask = bufferBarriersCount > 0 ? toStageFlags(stages, geometryEnabled, rtEnabled) : 0;
        thread_local std::vector<VkBufferMemoryBarrier> bufferMemoryBarriers;
        thread_local std::vector<VkImageMemoryBarrier> imageMemoryBarriers;
        bufferMemoryBarriers.clear();
        imageMemoryBarriers.clear();

        for (uint32_t i = 0; i < bufferBarriersCount; i++) {
            const RenderBufferBarrier &bufferBarrier = bufferBarriers[i];
            VulkanBuffer *interfaceBuffer = static_cast<VulkanBuffer *>(bufferBarrier.buffer);
            if (interfaceBuffer == nullptr || interfaceBuffer->vk == VK_NULL_HANDLE) continue; // WoS port
            VkBufferMemoryBarrier bufferMemoryBarrier = {};
            bufferMemoryBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            bufferMemoryBarrier.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT; // TODO
            bufferMemoryBarrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT; // TODO
            bufferMemoryBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bufferMemoryBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bufferMemoryBarrier.buffer = interfaceBuffer->vk;
            bufferMemoryBarrier.offset = 0;
            bufferMemoryBarrier.size = interfaceBuffer->desc.size;
            bufferMemoryBarriers.emplace_back(bufferMemoryBarrier);
            srcStageMask |= toStageFlags(interfaceBuffer->barrierStages, geometryEnabled, rtEnabled);
            interfaceBuffer->barrierStages = stages;
        }

        for (uint32_t i = 0; i < textureBarriersCount; i++) {
            const RenderTextureBarrier &textureBarrier = textureBarriers[i];
            VulkanTexture *interfaceTexture = static_cast<VulkanTexture *>(textureBarrier.texture);
            if (interfaceTexture == nullptr || interfaceTexture->vk == VK_NULL_HANDLE) continue; // WoS port
            const RenderTextureLayout oldLayout = interfaceTexture->textureLayout;
            const RenderTextureLayout newLayout = textureBarrier.layout;
            VkImageMemoryBarrier imageMemoryBarrier = {};
            imageMemoryBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            imageMemoryBarrier.image = interfaceTexture->vk;
            imageMemoryBarrier.srcAccessMask = toTextureSrcAccessFlags(oldLayout);
            imageMemoryBarrier.dstAccessMask = toTextureDstAccessFlags(newLayout);
            imageMemoryBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            imageMemoryBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            imageMemoryBarrier.oldLayout = toImageLayout(oldLayout);
            imageMemoryBarrier.newLayout = toImageLayout(newLayout);
            imageMemoryBarrier.subresourceRange.levelCount = interfaceTexture->desc.mipLevels;
            imageMemoryBarrier.subresourceRange.layerCount = interfaceTexture->desc.arraySize;
            imageMemoryBarrier.subresourceRange.aspectMask = toAspectFlags(interfaceTexture->desc.format, interfaceTexture->desc.flags);
            imageMemoryBarriers.emplace_back(imageMemoryBarrier);
            srcStageMask |= (oldLayout == RenderTextureLayout::PRESENT)
                                ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                                : toTextureStageFlags(oldLayout, interfaceTexture->barrierStages, geometryEnabled, rtEnabled);
            dstStageMask |= toTextureStageFlags(newLayout, stages, geometryEnabled, rtEnabled);
            interfaceTexture->textureLayout = newLayout;
            interfaceTexture->barrierStages = stages;
        }

        if (dstStageMask == 0) {
            dstStageMask = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
        }
        
        if (bufferMemoryBarriers.empty() && imageMemoryBarriers.empty()) {
            return;
        }

        VkCallScope vk_scope("vkCmdPipelineBarrier");
        vkCmdPipelineBarrier(vk, srcStageMask, dstStageMask, 0, 0, nullptr, uint32_t(bufferMemoryBarriers.size()), bufferMemoryBarriers.data(), uint32_t(imageMemoryBarriers.size()), imageMemoryBarriers.data());
    }

    void VulkanCommandList::dispatch(uint32_t threadGroupCountX, uint32_t threadGroupCountY, uint32_t threadGroupCountZ) {
        assert(activeComputePipelineLayout != nullptr);

        vkCmdDispatch(vk, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
    }

    void VulkanCommandList::traceRays(uint32_t width, uint32_t height, uint32_t depth, RenderBufferReference shaderBindingTable, const RenderShaderBindingGroupsInfo &shaderBindingGroupsInfo) {
        const VulkanBuffer *interfaceBuffer = static_cast<const VulkanBuffer *>(shaderBindingTable.ref);
        assert(interfaceBuffer != nullptr);
        assert((interfaceBuffer->desc.flags & RenderBufferFlag::SHADER_BINDING_TABLE) && "Buffer must allow being used as a shader binding table.");
        assert(activeRaytracingPipelineLayout != nullptr);

        VkBufferDeviceAddressInfo tableAddressInfo = {};
        tableAddressInfo.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        tableAddressInfo.buffer = interfaceBuffer->vk;

        const VkDeviceAddress tableAddress = getBufferDeviceAddressVk(queue->device->vk, &tableAddressInfo) + shaderBindingTable.offset;
        const RenderShaderBindingGroupInfo &rayGen = shaderBindingGroupsInfo.rayGen;
        const RenderShaderBindingGroupInfo &miss = shaderBindingGroupsInfo.miss;
        const RenderShaderBindingGroupInfo &hitGroup = shaderBindingGroupsInfo.hitGroup;
        const RenderShaderBindingGroupInfo &callable = shaderBindingGroupsInfo.callable;
        VkStridedDeviceAddressRegionKHR rayGenSbt = {};
        VkStridedDeviceAddressRegionKHR missSbt = {};
        VkStridedDeviceAddressRegionKHR hitSbt = {};
        VkStridedDeviceAddressRegionKHR callableSbt = {};
        rayGenSbt.deviceAddress = (rayGen.size > 0) ? (tableAddress + rayGen.offset + rayGen.startIndex * rayGen.stride) : 0;
        rayGenSbt.size = rayGen.stride; // RayGen is a special case where the size must be the same as the stride.
        rayGenSbt.stride = rayGen.stride;
        missSbt.deviceAddress = (miss.size > 0) ? (tableAddress + miss.offset + miss.startIndex * miss.stride) : 0;
        missSbt.size = miss.size;
        missSbt.stride = miss.stride;
        hitSbt.deviceAddress = (hitGroup.size > 0) ? (tableAddress + hitGroup.offset + hitGroup.startIndex * hitGroup.stride) : 0;
        hitSbt.size = hitGroup.size;
        hitSbt.stride = hitGroup.stride;
        callableSbt.deviceAddress = (callable.size > 0) ? (tableAddress + callable.offset + callable.startIndex * callable.stride) : 0;
        callableSbt.size = callable.size;
        callableSbt.stride = callable.stride;
        vkCmdTraceRaysKHR(vk, &rayGenSbt, &missSbt, &hitSbt, &callableSbt, width, height, depth);
    }

    void VulkanCommandList::drawInstanced(uint32_t vertexCountPerInstance, uint32_t instanceCount, uint32_t startVertexLocation, uint32_t startInstanceLocation) {
        assert(activeGraphicsPipelineLayout != nullptr);
        checkActiveRenderPass();

        VkCallScope vk_scope("vkCmdDraw");
        vkCmdDraw(vk, vertexCountPerInstance, instanceCount, startVertexLocation, startInstanceLocation);
    }
    
    void VulkanCommandList::drawIndexedInstanced(uint32_t indexCountPerInstance, uint32_t instanceCount, uint32_t startIndexLocation, int32_t baseVertexLocation, uint32_t startInstanceLocation) {
        assert(activeGraphicsPipelineLayout != nullptr);
        checkActiveRenderPass();

        VkCallScope vk_scope("vkCmdDrawIndexed");
        vkCmdDrawIndexed(vk, indexCountPerInstance, instanceCount, startIndexLocation, baseVertexLocation, startInstanceLocation);
    }

    void VulkanCommandList::setPipeline(const RenderPipeline *pipeline) {
        assert(pipeline != nullptr);

        const VulkanPipeline *interfacePipeline = static_cast<const VulkanPipeline *>(pipeline);
        switch (interfacePipeline->type) {
        case VulkanPipeline::Type::Compute: {
            const VulkanComputePipeline *computePipeline = static_cast<const VulkanComputePipeline *>(interfacePipeline);
            vkCmdBindPipeline(vk, VK_PIPELINE_BIND_POINT_COMPUTE, computePipeline->vk);
            break;
        }
        case VulkanPipeline::Type::Graphics: {
            const VulkanGraphicsPipeline *graphicsPipeline = static_cast<const VulkanGraphicsPipeline *>(interfacePipeline);
            VkCallScope vk_scope("vkCmdBindPipeline");
            vkCmdBindPipeline(vk, VK_PIPELINE_BIND_POINT_GRAPHICS, graphicsPipeline->vk);
            break;
        }
        case VulkanPipeline::Type::Raytracing: {
            const VulkanRaytracingPipeline *raytracingPipeline = static_cast<const VulkanRaytracingPipeline *>(interfacePipeline);
            vkCmdBindPipeline(vk, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, raytracingPipeline->vk);
            break;
        }
        default:
            assert(false && "Unknown pipeline type.");
            break;
        }
    }

    void VulkanCommandList::setComputePipelineLayout(const RenderPipelineLayout *pipelineLayout) {
        assert(pipelineLayout != nullptr);

        activeComputePipelineLayout = static_cast<const VulkanPipelineLayout *>(pipelineLayout);
    }

    void VulkanCommandList::setComputePushConstants(uint32_t rangeIndex, const void *data, uint32_t offset, uint32_t size) {
        assert(activeComputePipelineLayout != nullptr);
        assert(rangeIndex < activeComputePipelineLayout->pushConstantRanges.size());
        
        const VkPushConstantRange &range = activeComputePipelineLayout->pushConstantRanges[rangeIndex];
        vkCmdPushConstants(vk, activeComputePipelineLayout->vk, range.stageFlags & VK_SHADER_STAGE_COMPUTE_BIT, range.offset + offset, size == 0 ? range.size : size, data);
    }

    void VulkanCommandList::setComputeDescriptorSet(RenderDescriptorSet *descriptorSet, uint32_t setIndex) {
        setDescriptorSet(VK_PIPELINE_BIND_POINT_COMPUTE, activeComputePipelineLayout, descriptorSet, setIndex);
    }

    void VulkanCommandList::setGraphicsPipelineLayout(const RenderPipelineLayout *pipelineLayout) {
        assert(pipelineLayout != nullptr);

        activeGraphicsPipelineLayout = static_cast<const VulkanPipelineLayout *>(pipelineLayout);
    }

    void VulkanCommandList::setGraphicsPushConstants(uint32_t rangeIndex, const void *data, uint32_t offset, uint32_t size) {
        assert(activeGraphicsPipelineLayout != nullptr);
        assert(rangeIndex < activeGraphicsPipelineLayout->pushConstantRanges.size());

        const VkPushConstantRange &range = activeGraphicsPipelineLayout->pushConstantRanges[rangeIndex];
        VkCallScope vk_scope("vkCmdPushConstants");
        vkCmdPushConstants(vk, activeGraphicsPipelineLayout->vk, range.stageFlags & VK_SHADER_STAGE_ALL_GRAPHICS, range.offset + offset, size == 0 ? range.size : size, data);
    }

    void VulkanCommandList::setGraphicsDescriptorSet(RenderDescriptorSet *descriptorSet, uint32_t setIndex) {
        setDescriptorSet(VK_PIPELINE_BIND_POINT_GRAPHICS, activeGraphicsPipelineLayout, descriptorSet, setIndex);
    }

    void VulkanCommandList::setGraphicsRootDescriptor(RenderBufferReference bufferReference, uint32_t rootDescriptorIndex) {
        assert(false && "Root descriptors are not supported in Vulkan.");
    }

    void VulkanCommandList::setRaytracingPipelineLayout(const RenderPipelineLayout *pipelineLayout) {
        assert(pipelineLayout != nullptr);

        activeRaytracingPipelineLayout = static_cast<const VulkanPipelineLayout *>(pipelineLayout);
    }

    void VulkanCommandList::setRaytracingPushConstants(uint32_t rangeIndex, const void *data, uint32_t offset, uint32_t size) {
        assert(activeRaytracingPipelineLayout != nullptr);
        assert(rangeIndex < activeRaytracingPipelineLayout->pushConstantRanges.size());

        const VkPushConstantRange &range = activeRaytracingPipelineLayout->pushConstantRanges[rangeIndex];
        const VkShaderStageFlags raytracingStageFlags = VK_SHADER_STAGE_RAYGEN_BIT_KHR | VK_SHADER_STAGE_ANY_HIT_BIT_KHR | VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR |
            VK_SHADER_STAGE_MISS_BIT_KHR | VK_SHADER_STAGE_INTERSECTION_BIT_KHR | VK_SHADER_STAGE_CALLABLE_BIT_KHR;

        vkCmdPushConstants(vk, activeRaytracingPipelineLayout->vk, range.stageFlags & raytracingStageFlags, range.offset + offset, size == 0 ? range.size : size, data);
    }

    void VulkanCommandList::setRaytracingDescriptorSet(RenderDescriptorSet *descriptorSet, uint32_t setIndex) {
        setDescriptorSet(VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, activeRaytracingPipelineLayout, descriptorSet, setIndex);
    }

    void VulkanCommandList::setIndexBuffer(const RenderIndexBufferView *view) {
        if (view != nullptr) {
            const VulkanBuffer *interfaceBuffer = static_cast<const VulkanBuffer *>(view->buffer.ref);
            vkCmdBindIndexBuffer(vk, (interfaceBuffer != nullptr) ? interfaceBuffer->vk : VK_NULL_HANDLE, view->buffer.offset, toIndexType(view->format));
        }
    }

    void VulkanCommandList::setVertexBuffers(uint32_t startSlot, const RenderVertexBufferView *views, uint32_t viewCount, const RenderInputSlot *inputSlots) {
        if ((views != nullptr) && (viewCount > 0)) {
            // Input slots aren't actually used by Vulkan as the stride is baked into the pipeline, but we validate it for the sake of consistency with D3D12.
            assert(inputSlots != nullptr);

            thread_local std::vector<VkBuffer> bufferVector;
            thread_local std::vector<VkDeviceSize> offsetVector;
            bufferVector.clear();
            offsetVector.clear();
            for (uint32_t i = 0; i < viewCount; i++) {
                const VulkanBuffer *interfaceBuffer = static_cast<const VulkanBuffer *>(views[i].buffer.ref);
                if ((interfaceBuffer == nullptr) && !queue->device->nullDescriptorSupported) {
                    interfaceBuffer = static_cast<const VulkanBuffer *>(queue->device->nullBuffer.get());
                }

                bufferVector.emplace_back((interfaceBuffer != nullptr) ? interfaceBuffer->vk : VK_NULL_HANDLE);
                offsetVector.emplace_back(views[i].buffer.offset);
            }

            vkCmdBindVertexBuffers(vk, startSlot, viewCount, bufferVector.data(), offsetVector.data());
        }
    }

    void VulkanCommandList::setViewports(const RenderViewport *viewports, uint32_t count) {
        // WoS port: pipelines declare viewportCount = 1; clamp multi-viewport submissions so
        // Mali-G720 never enters its multi-viewport state path.
        if (count > 1 && viewports != nullptr) {
            count = 1;
        }
        if (count == 1 && viewports != nullptr) {
            RenderViewport sanitized = viewports[0];
            if (!std::isfinite(sanitized.x)) sanitized.x = 0.0f;
            if (!std::isfinite(sanitized.y)) sanitized.y = 0.0f;
            sanitized.width = std::isfinite(sanitized.width) ? std::max(1.0f, sanitized.width) : 1.0f;
            sanitized.height = std::isfinite(sanitized.height) ? std::max(1.0f, sanitized.height) : 1.0f;
            if (!std::isfinite(sanitized.minDepth)) sanitized.minDepth = 0.0f;
            if (!std::isfinite(sanitized.maxDepth)) sanitized.maxDepth = 1.0f;

            if (hasCachedViewport &&
                cachedViewport.x == sanitized.x &&
                cachedViewport.y == sanitized.y &&
                cachedViewport.width == sanitized.width &&
                cachedViewport.height == sanitized.height &&
                cachedViewport.minDepth == sanitized.minDepth &&
                cachedViewport.maxDepth == sanitized.maxDepth) {
                return;
            }
            cachedViewport = sanitized;
            hasCachedViewport = true;

            VkViewport viewport = VkViewport{ sanitized.x, sanitized.y, sanitized.width, sanitized.height, sanitized.minDepth, sanitized.maxDepth };
            VkCallScope vk_scope("vkCmdSetViewport");
            vkCmdSetViewport(vk, 0, 1, &viewport);
        }
    }

    void VulkanCommandList::setScissors(const RenderRect *scissorRects, uint32_t count) {
        // WoS port: pipelines declare scissorCount = 1; clamp multi-scissor submissions to match.
        if (count > 1 && scissorRects != nullptr) {
            count = 1;
        }
        if (count == 1 && scissorRects != nullptr) {
            RenderRect sanitized;
            sanitized.left = std::max(0, scissorRects[0].left);
            sanitized.top = std::max(0, scissorRects[0].top);
            sanitized.right = std::max(sanitized.left, scissorRects[0].right);
            sanitized.bottom = std::max(sanitized.top, scissorRects[0].bottom);
            if (hasCachedScissor &&
                cachedScissor.left == sanitized.left &&
                cachedScissor.top == sanitized.top &&
                cachedScissor.right == sanitized.right &&
                cachedScissor.bottom == sanitized.bottom) {
                return;
            }
            cachedScissor = sanitized;
            hasCachedScissor = true;

            VkRect2D scissor = VkRect2D{ VkOffset2D{ sanitized.left, sanitized.top }, VkExtent2D{ uint32_t(sanitized.right - sanitized.left), uint32_t(sanitized.bottom - sanitized.top) } };
            VkCallScope vk_scope("vkCmdSetScissor");
            vkCmdSetScissor(vk, 0, 1, &scissor);
        }
    }

    void VulkanCommandList::setFramebuffer(const RenderFramebuffer *framebuffer) {
        const VulkanFramebuffer *interfaceFramebuffer = static_cast<const VulkanFramebuffer *>(framebuffer);
        if (interfaceFramebuffer != nullptr && interfaceFramebuffer == targetFramebuffer) {
            return;
        }

        endActiveRenderPass();

        pendingDiscardFramebuffer = nullptr;
        targetFramebuffer = interfaceFramebuffer;
    }

    void VulkanCommandList::setDepthBias(float depthBias, float depthBiasClamp, float slopeScaledDepthBias) {
        vkCmdSetDepthBias(vk, depthBias, depthBiasClamp, slopeScaledDepthBias);
    }

    static void clearCommonRectVector(uint32_t width, uint32_t height, const RenderRect *clearRects, uint32_t clearRectsCount, std::vector<VkClearRect> &rectVector) {
        rectVector.clear();

        if (clearRectsCount > 0) {
            for (uint32_t i = 0; i < clearRectsCount; i++) {
                VkClearRect clearRect;
                clearRect.rect.offset.x = clearRects[i].left;
                clearRect.rect.offset.y = clearRects[i].top;
                clearRect.rect.extent.width = clearRects[i].right - clearRects[i].left;
                clearRect.rect.extent.height = clearRects[i].bottom - clearRects[i].top;
                clearRect.baseArrayLayer = 0;
                clearRect.layerCount = 1;
                rectVector.emplace_back(clearRect);
            }
        }
        else {
            VkClearRect clearRect;
            clearRect.rect.offset.x = 0;
            clearRect.rect.offset.y = 0;
            clearRect.rect.extent.width = width;
            clearRect.rect.extent.height = height;
            clearRect.baseArrayLayer = 0;
            clearRect.layerCount = 1;
            rectVector.emplace_back(clearRect);
        }
    }

    void VulkanCommandList::clearColor(uint32_t attachmentIndex, RenderColor colorValue, const RenderRect *clearRects, uint32_t clearRectsCount) {
        assert(targetFramebuffer != nullptr);
        assert(attachmentIndex < targetFramebuffer->colorAttachments.size());
        assert((clearRectsCount == 0) || (clearRects != nullptr));

        if (activeRenderPass == VK_NULL_HANDLE && clearRectsCount == 0 &&
            targetFramebuffer->clearWholeRenderPass != VK_NULL_HANDLE &&
            (targetFramebuffer->depthAttachment == nullptr ||
             pendingDiscardFramebuffer == targetFramebuffer)) {
            VkRenderPassBeginInfo beginInfo = {};
            beginInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            beginInfo.renderPass = targetFramebuffer->clearWholeRenderPass;
            beginInfo.framebuffer = targetFramebuffer->vk;
            beginInfo.renderArea.extent.width = targetFramebuffer->width;
            beginInfo.renderArea.extent.height = targetFramebuffer->height;
            vkCmdBeginRenderPass(vk, &beginInfo, VkSubpassContents::VK_SUBPASS_CONTENTS_INLINE);
            activeRenderPass = targetFramebuffer->clearWholeRenderPass;
            pendingDiscardFramebuffer = nullptr;
        } else {
            checkActiveRenderPass();
        }

        thread_local std::vector<VkClearRect> rectVector;
        clearCommonRectVector(targetFramebuffer->getWidth(), targetFramebuffer->getHeight(), clearRects, clearRectsCount, rectVector);

        VkClearAttachment attachment = {};
        auto &rgba = attachment.clearValue.color.float32;
        rgba[0] = colorValue.r;
        rgba[1] = colorValue.g;
        rgba[2] = colorValue.b;
        rgba[3] = colorValue.a;
        attachment.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        attachment.colorAttachment = attachmentIndex;
        vkCmdClearAttachments(vk, 1, &attachment, uint32_t(rectVector.size()), rectVector.data());
    }

    void VulkanCommandList::clearDepthStencil(bool clearDepth, bool clearStencil, float depthValue, uint32_t stencilValue, const RenderRect *clearRects, uint32_t clearRectsCount) {
        assert(targetFramebuffer != nullptr);
        assert((clearRectsCount == 0) || (clearRects != nullptr));

        if (activeRenderPass == VK_NULL_HANDLE && clearRectsCount == 0 &&
            targetFramebuffer->clearWholeRenderPass != VK_NULL_HANDLE &&
            (targetFramebuffer->colorAttachments.empty() ||
             pendingDiscardFramebuffer == targetFramebuffer) && clearDepth &&
            (clearStencil || !RenderFormatIsStencil(targetFramebuffer->depthAttachment->desc.format))) {
            VkRenderPassBeginInfo beginInfo = {};
            beginInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            beginInfo.renderPass = targetFramebuffer->clearWholeRenderPass;
            beginInfo.framebuffer = targetFramebuffer->vk;
            beginInfo.renderArea.extent.width = targetFramebuffer->width;
            beginInfo.renderArea.extent.height = targetFramebuffer->height;
            vkCmdBeginRenderPass(vk, &beginInfo, VkSubpassContents::VK_SUBPASS_CONTENTS_INLINE);
            activeRenderPass = targetFramebuffer->clearWholeRenderPass;
            pendingDiscardFramebuffer = nullptr;
        } else {
            checkActiveRenderPass();
        }

        thread_local std::vector<VkClearRect> rectVector;
        clearCommonRectVector(targetFramebuffer->getWidth(), targetFramebuffer->getHeight(), clearRects, clearRectsCount, rectVector);

        VkClearAttachment attachment = {};
        attachment.clearValue.depthStencil.depth = depthValue;
        attachment.clearValue.depthStencil.stencil = stencilValue;

        if (clearDepth) {
            attachment.aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
        }
        if (clearStencil) {
            attachment.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
        }

        vkCmdClearAttachments(vk, 1, &attachment, uint32_t(rectVector.size()), rectVector.data());
    }

    void VulkanCommandList::copyBufferRegion(RenderBufferReference dstBuffer, RenderBufferReference srcBuffer, uint64_t size) {
        endActiveRenderPass();

        assert(dstBuffer.ref != nullptr);
        assert(srcBuffer.ref != nullptr);

        const VulkanBuffer *interfaceDstBuffer = static_cast<const VulkanBuffer *>(dstBuffer.ref);
        const VulkanBuffer *interfaceSrcBuffer = static_cast<const VulkanBuffer *>(srcBuffer.ref);
        VkBufferCopy bufferCopy = {};
        bufferCopy.dstOffset = dstBuffer.offset;
        bufferCopy.srcOffset = srcBuffer.offset;
        bufferCopy.size = size;
        VkCallScope vk_scope("vkCmdCopyBuffer(region)");
        vkCmdCopyBuffer(vk, interfaceSrcBuffer->vk, interfaceDstBuffer->vk, 1, &bufferCopy);
    }

    void VulkanCommandList::copyTextureRegion(const RenderTextureCopyLocation &dstLocation, const RenderTextureCopyLocation &srcLocation, uint32_t dstX, uint32_t dstY, uint32_t dstZ, const RenderBox *srcBox) {
        endActiveRenderPass();
        
        assert(dstLocation.type != RenderTextureCopyType::UNKNOWN);
        assert(srcLocation.type != RenderTextureCopyType::UNKNOWN);

        const VulkanTexture *dstTexture = static_cast<const VulkanTexture *>(dstLocation.texture);
        const VulkanTexture *srcTexture = static_cast<const VulkanTexture *>(srcLocation.texture);
        const VulkanBuffer *dstBuffer = static_cast<const VulkanBuffer *>(dstLocation.buffer);
        const VulkanBuffer *srcBuffer = static_cast<const VulkanBuffer *>(srcLocation.buffer);
        if ((dstLocation.type == RenderTextureCopyType::SUBRESOURCE) && (srcLocation.type == RenderTextureCopyType::PLACED_FOOTPRINT)) {
            assert(dstTexture != nullptr);
            assert(srcBuffer != nullptr);

            const uint32_t blockWidth = RenderFormatBlockWidth(dstTexture->desc.format);
            VkBufferImageCopy imageCopy = {};
            imageCopy.bufferOffset = srcLocation.placedFootprint.offset;
            imageCopy.bufferRowLength = ((srcLocation.placedFootprint.rowWidth + blockWidth - 1) / blockWidth) * blockWidth;
            imageCopy.bufferImageHeight = ((srcLocation.placedFootprint.height + blockWidth - 1) / blockWidth) * blockWidth;
            imageCopy.imageSubresource.aspectMask = toAspectFlags(dstTexture->desc.format, dstTexture->desc.flags);
            imageCopy.imageSubresource.baseArrayLayer = dstLocation.subresource.arrayIndex;
            imageCopy.imageSubresource.layerCount = 1;
            imageCopy.imageSubresource.mipLevel = dstLocation.subresource.mipLevel;
            imageCopy.imageOffset.x = dstX;
            imageCopy.imageOffset.y = dstY;
            imageCopy.imageOffset.z = dstZ;
            imageCopy.imageExtent.width = srcLocation.placedFootprint.width;
            imageCopy.imageExtent.height = srcLocation.placedFootprint.height;
            imageCopy.imageExtent.depth = srcLocation.placedFootprint.depth;
            VkCallScope vk_scope("vkCmdCopyBufferToImage");
            vkCmdCopyBufferToImage(vk, srcBuffer->vk, dstTexture->vk, toImageLayout(dstTexture->textureLayout), 1, &imageCopy);
        }
        else {
            VkImageCopy imageCopy = {};
            imageCopy.srcSubresource.aspectMask = toAspectFlags(srcTexture->desc.format, srcTexture->desc.flags);
            imageCopy.srcSubresource.baseArrayLayer = srcLocation.subresource.arrayIndex;
            imageCopy.srcSubresource.layerCount = 1;
            imageCopy.srcSubresource.mipLevel = srcLocation.subresource.mipLevel;
            imageCopy.dstSubresource.aspectMask = toAspectFlags(dstTexture->desc.format, dstTexture->desc.flags);
            imageCopy.dstSubresource.baseArrayLayer = dstLocation.subresource.arrayIndex;
            imageCopy.dstSubresource.layerCount = 1;
            imageCopy.dstSubresource.mipLevel = dstLocation.subresource.mipLevel;
            imageCopy.dstOffset.x = dstX;
            imageCopy.dstOffset.y = dstY;
            imageCopy.dstOffset.z = dstZ;

            if (srcBox != nullptr) {
                imageCopy.srcOffset.x = srcBox->left;
                imageCopy.srcOffset.y = srcBox->top;
                imageCopy.srcOffset.z = srcBox->front;
                imageCopy.extent.width = srcBox->right - srcBox->left;
                imageCopy.extent.height = srcBox->bottom - srcBox->top;
                imageCopy.extent.depth = srcBox->back - srcBox->front;
            }
            else {
                imageCopy.srcOffset.x = 0;
                imageCopy.srcOffset.y = 0;
                imageCopy.srcOffset.z = 0;
                imageCopy.extent.width = srcTexture->desc.width;
                imageCopy.extent.height = srcTexture->desc.height;
                imageCopy.extent.depth = srcTexture->desc.depth;
            }

            VkCallScope vk_scope("vkCmdCopyImage");
            vkCmdCopyImage(vk, srcTexture->vk, toImageLayout(srcTexture->textureLayout), dstTexture->vk, toImageLayout(dstTexture->textureLayout), 1, &imageCopy);
        }
    }

    void VulkanCommandList::copyBuffer(const RenderBuffer *dstBuffer, const RenderBuffer *srcBuffer) {
        endActiveRenderPass();

        assert(dstBuffer != nullptr);
        assert(srcBuffer != nullptr);
        
        const VulkanBuffer *interfaceDstBuffer = static_cast<const VulkanBuffer *>(dstBuffer);
        const VulkanBuffer *interfaceSrcBuffer = static_cast<const VulkanBuffer *>(srcBuffer);
        VkBufferCopy bufferCopy = {};
        bufferCopy.dstOffset = 0;
        bufferCopy.srcOffset = 0;
        bufferCopy.size = interfaceDstBuffer->desc.size;
        VkCallScope vk_scope("vkCmdCopyBuffer(full)");
        vkCmdCopyBuffer(vk, interfaceSrcBuffer->vk, interfaceDstBuffer->vk, 1, &bufferCopy);
    }

    void VulkanCommandList::copyTexture(const RenderTexture *dstTexture, const RenderTexture *srcTexture) {
        endActiveRenderPass();

        assert(dstTexture != nullptr);
        assert(srcTexture != nullptr);

        thread_local std::vector<VkImageCopy> imageCopies;
        imageCopies.clear();

        const VulkanTexture *dst = static_cast<const VulkanTexture *>(dstTexture);
        const VulkanTexture *src = static_cast<const VulkanTexture *>(srcTexture);
        VkImageLayout srcLayout = toImageLayout(src->textureLayout);
        VkImageLayout dstLayout = toImageLayout(dst->textureLayout);
        VkImageCopy imageCopy = {};
        imageCopy.srcSubresource.aspectMask = toAspectFlags(src->desc.format, src->desc.flags);
        imageCopy.srcSubresource.baseArrayLayer = 0;
        imageCopy.srcSubresource.layerCount = 1;
        imageCopy.dstSubresource.aspectMask = toAspectFlags(dst->desc.format, dst->desc.flags);
        imageCopy.dstSubresource.baseArrayLayer = 0;
        imageCopy.dstSubresource.layerCount = 1;
        imageCopy.extent.width = uint32_t(dst->desc.width);
        imageCopy.extent.height = dst->desc.height;
        imageCopy.extent.depth = dst->desc.depth;

        assert(dst->desc.mipLevels > 0);
        assert(src->desc.mipLevels == dst->desc.mipLevels);

        for (uint32_t i = 0; i < dst->desc.mipLevels; i++) {
            imageCopy.srcSubresource.mipLevel = i;
            imageCopy.dstSubresource.mipLevel = i;
            imageCopies.emplace_back(imageCopy);
        }

        VkCallScope vk_scope("vkCmdCopyImage(full)");
        vkCmdCopyImage(vk, src->vk, srcLayout, dst->vk, dstLayout, uint32_t(imageCopies.size()), imageCopies.data());
    }

    void VulkanCommandList::resolveTexture(const RenderTexture *dstTexture, const RenderTexture *srcTexture) {
        resolveTextureRegion(dstTexture, 0, 0, srcTexture, nullptr, RenderResolveMode::AVERAGE);
    }

    void VulkanCommandList::resolveTextureRegion(const RenderTexture *dstTexture, uint32_t dstX, uint32_t dstY, const RenderTexture *srcTexture, const RenderRect *srcRect, RenderResolveMode resolveMode) {
        assert(dstTexture != nullptr);
        assert(srcTexture != nullptr);
        assert(resolveMode == RenderResolveMode::AVERAGE && "Vulkan only supports AVERAGE resolve mode.");

        thread_local std::vector<VkImageResolve> imageResolves;
        imageResolves.clear();

        const VulkanTexture *dst = static_cast<const VulkanTexture *>(dstTexture);
        const VulkanTexture *src = static_cast<const VulkanTexture *>(srcTexture);
        VkImageLayout srcLayout = toImageLayout(src->textureLayout);
        VkImageLayout dstLayout = toImageLayout(dst->textureLayout);
        VkImageResolve imageResolve = {};
        imageResolve.srcSubresource.aspectMask = toAspectFlags(src->desc.format, src->desc.flags);
        imageResolve.srcSubresource.baseArrayLayer = 0;
        imageResolve.srcSubresource.layerCount = 1;
        imageResolve.dstOffset.x = dstX;
        imageResolve.dstOffset.y = dstY;
        imageResolve.dstSubresource.aspectMask = toAspectFlags(dst->desc.format, dst->desc.flags);
        imageResolve.dstSubresource.baseArrayLayer = 0;
        imageResolve.dstSubresource.layerCount = 1;
        imageResolve.extent.depth = dst->desc.depth;

        if (srcRect != nullptr) {
            imageResolve.srcOffset.x = srcRect->left;
            imageResolve.srcOffset.y = srcRect->top;
            imageResolve.extent.width = (srcRect->right - srcRect->left);
            imageResolve.extent.height = (srcRect->bottom - srcRect->top);
        }
        else {
            imageResolve.extent.width = uint32_t(dst->desc.width);
            imageResolve.extent.height = dst->desc.height;
        }

        assert(dst->desc.mipLevels > 0);
        assert(src->desc.mipLevels == dst->desc.mipLevels);

        for (uint32_t i = 0; i < dst->desc.mipLevels; i++) {
            imageResolve.srcSubresource.mipLevel = i;
            imageResolve.dstSubresource.mipLevel = i;
            imageResolves.emplace_back(imageResolve);
        }

        VkCallScope vk_scope("vkCmdResolveImage");
        vkCmdResolveImage(vk, src->vk, srcLayout, dst->vk, dstLayout, uint32_t(imageResolves.size()), imageResolves.data());
    }
    
    void VulkanCommandList::buildBottomLevelAS(const RenderAccelerationStructure *dstAccelerationStructure, RenderBufferReference scratchBuffer, const RenderBottomLevelASBuildInfo &buildInfo) {
        assert(dstAccelerationStructure != nullptr);
        assert(scratchBuffer.ref != nullptr);

        const VulkanAccelerationStructure *interfaceAccelerationStructure = static_cast<const VulkanAccelerationStructure *>(dstAccelerationStructure);
        assert(interfaceAccelerationStructure->type == RenderAccelerationStructureType::BOTTOM_LEVEL);

        const VulkanBuffer *interfaceScratchBuffer = static_cast<const VulkanBuffer *>(scratchBuffer.ref);
        assert((interfaceScratchBuffer->desc.flags & RenderBufferFlag::ACCELERATION_STRUCTURE_SCRATCH) && "Scratch buffer must be allowed.");

        VkBufferDeviceAddressInfo scratchAddressInfo = {};
        scratchAddressInfo.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        scratchAddressInfo.buffer = interfaceScratchBuffer->vk;

        VkAccelerationStructureBuildGeometryInfoKHR buildGeometryInfo = {};
        buildGeometryInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        buildGeometryInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        buildGeometryInfo.flags = toRTASBuildFlags(buildInfo.preferFastBuild, buildInfo.preferFastTrace);
        buildGeometryInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        buildGeometryInfo.dstAccelerationStructure = interfaceAccelerationStructure->vk;
        buildGeometryInfo.scratchData.deviceAddress = getBufferDeviceAddressVk(queue->device->vk, &scratchAddressInfo) + scratchBuffer.offset;
        buildGeometryInfo.pGeometries = reinterpret_cast<const VkAccelerationStructureGeometryKHR *>(buildInfo.buildData.data());
        buildGeometryInfo.geometryCount = buildInfo.meshCount;

        VkAccelerationStructureBuildRangeInfoKHR buildRangeInfo = {};
        buildRangeInfo.primitiveCount = buildInfo.primitiveCount;
        buildRangeInfo.primitiveOffset = 0;
        buildRangeInfo.firstVertex = 0;
        buildRangeInfo.transformOffset = 0;

        VkAccelerationStructureBuildRangeInfoKHR *buildRangeInfoPtr = &buildRangeInfo;
        vkCmdBuildAccelerationStructuresKHR(vk, 1, &buildGeometryInfo, &buildRangeInfoPtr);
    }

    void VulkanCommandList::buildTopLevelAS(const RenderAccelerationStructure *dstAccelerationStructure, RenderBufferReference scratchBuffer, RenderBufferReference instancesBuffer, const RenderTopLevelASBuildInfo &buildInfo) {
        assert(dstAccelerationStructure != nullptr);
        assert(scratchBuffer.ref != nullptr);
        assert(instancesBuffer.ref != nullptr);

        const VulkanAccelerationStructure *interfaceAccelerationStructure = static_cast<const VulkanAccelerationStructure *>(dstAccelerationStructure);
        assert(interfaceAccelerationStructure->type == RenderAccelerationStructureType::TOP_LEVEL);

        const VulkanBuffer *interfaceScratchBuffer = static_cast<const VulkanBuffer *>(scratchBuffer.ref);
        assert((interfaceScratchBuffer->desc.flags & RenderBufferFlag::ACCELERATION_STRUCTURE_SCRATCH) && "Scratch buffer must be allowed.");

        VkBufferDeviceAddressInfo scratchAddressInfo = {};
        scratchAddressInfo.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        scratchAddressInfo.buffer = interfaceScratchBuffer->vk;

        const VulkanBuffer *interfaceInstancesBuffer = static_cast<const VulkanBuffer *>(instancesBuffer.ref);
        assert((interfaceInstancesBuffer->desc.flags & RenderBufferFlag::ACCELERATION_STRUCTURE_INPUT) && "Acceleration structure input must be allowed.");

        VkBufferDeviceAddressInfo instancesAddressInfo = {};
        instancesAddressInfo.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        instancesAddressInfo.buffer = interfaceInstancesBuffer->vk;

        VkAccelerationStructureGeometryKHR topGeometry = {};
        topGeometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        topGeometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;

        VkAccelerationStructureGeometryInstancesDataKHR &instancesData = topGeometry.geometry.instances;
        instancesData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
        instancesData.data.deviceAddress = getBufferDeviceAddressVk(queue->device->vk, &instancesAddressInfo) + instancesBuffer.offset;

        VkAccelerationStructureBuildGeometryInfoKHR buildGeometryInfo = {};
        buildGeometryInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        buildGeometryInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        buildGeometryInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        buildGeometryInfo.dstAccelerationStructure = interfaceAccelerationStructure->vk;
        buildGeometryInfo.scratchData.deviceAddress = getBufferDeviceAddressVk(queue->device->vk, &scratchAddressInfo) + scratchBuffer.offset;
        buildGeometryInfo.pGeometries = &topGeometry;
        buildGeometryInfo.geometryCount = 1;

        VkAccelerationStructureBuildRangeInfoKHR buildRangeInfo = {};
        buildRangeInfo.primitiveCount = buildInfo.instanceCount;
        buildRangeInfo.primitiveOffset = 0;
        buildRangeInfo.firstVertex = 0;
        buildRangeInfo.transformOffset = 0;

        VkAccelerationStructureBuildRangeInfoKHR *buildRangeInfoPtr = &buildRangeInfo;
        vkCmdBuildAccelerationStructuresKHR(vk, 1, &buildGeometryInfo, &buildRangeInfoPtr);
    }

    void VulkanCommandList::discardTexture(const RenderTexture* texture) {
        // Not required in Vulkan.
    }

    void VulkanCommandList::discardOnNextPass() {
        pendingDiscardFramebuffer = targetFramebuffer;
    }

    void VulkanCommandList::resetQueryPool(const RenderQueryPool *queryPool, uint32_t queryFirstIndex, uint32_t queryCount) {
        if (vkCmdResetQueryPool == nullptr) {
            return;
        }
        assert(queryPool != nullptr);

        const VulkanQueryPool *interfaceQueryPool = static_cast<const VulkanQueryPool *>(queryPool);
        vkCmdResetQueryPool(vk, interfaceQueryPool->vk, queryFirstIndex, queryCount);
    }

    void VulkanCommandList::writeTimestamp(const RenderQueryPool *queryPool, uint32_t queryIndex) {
        if (vkCmdWriteTimestamp == nullptr) {
            return;
        }
        assert(queryPool != nullptr);

        const VulkanQueryPool *interfaceQueryPool = static_cast<const VulkanQueryPool *>(queryPool);
        vkCmdWriteTimestamp(vk, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, interfaceQueryPool->vk, queryIndex);
    }

    void VulkanCommandList::checkActiveRenderPass() {
        assert(targetFramebuffer != nullptr);
        
        if (activeRenderPass == VK_NULL_HANDLE) {
            VkRenderPass selectedPass = targetFramebuffer->renderPass;
            if (pendingDiscardFramebuffer == targetFramebuffer &&
                targetFramebuffer->clearWholeRenderPass != VK_NULL_HANDLE) {
                selectedPass = targetFramebuffer->clearWholeRenderPass;
            } else if (targetFramebuffer->discardRenderPass != VK_NULL_HANDLE) {
                bool alreadyDiscarded = false;
                for (uint32_t i = 0; i < discardedFramebufferCount; i++) {
                    if (discardedFramebuffers[i] == targetFramebuffer) {
                        alreadyDiscarded = true;
                        break;
                    }
                }
                if (!alreadyDiscarded) {
                    selectedPass = targetFramebuffer->discardRenderPass;
                    if (discardedFramebufferCount < MaxTrackedDiscardFramebuffers) {
                        discardedFramebuffers[discardedFramebufferCount++] = targetFramebuffer;
                    }
                }
            }
            VkRenderPassBeginInfo beginInfo = {};
            beginInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            beginInfo.renderPass = selectedPass;
            beginInfo.framebuffer = targetFramebuffer->vk;
            beginInfo.renderArea.extent.width = targetFramebuffer->width;
            beginInfo.renderArea.extent.height = targetFramebuffer->height;
            VkCallScope vk_scope("vkCmdBeginRenderPass");
            vkCmdBeginRenderPass(vk, &beginInfo, VkSubpassContents::VK_SUBPASS_CONTENTS_INLINE);
            activeRenderPass = selectedPass;
        }
        pendingDiscardFramebuffer = nullptr;
    }

    void VulkanCommandList::endActiveRenderPass() {
        if (activeRenderPass != VK_NULL_HANDLE) {
            VkCallScope vk_scope("vkCmdEndRenderPass");
            vkCmdEndRenderPass(vk);
            activeRenderPass = VK_NULL_HANDLE;
        }
        pendingDiscardFramebuffer = nullptr;
    }

    void VulkanCommandList::setDescriptorSet(VkPipelineBindPoint bindPoint, const VulkanPipelineLayout *pipelineLayout, const RenderDescriptorSet *descriptorSet, uint32_t setIndex) {
        assert(pipelineLayout != nullptr);
        assert(descriptorSet != nullptr);
        assert(setIndex < pipelineLayout->descriptorSetLayouts.size());

        const VulkanDescriptorSet *interfaceSet = static_cast<const VulkanDescriptorSet *>(descriptorSet);
        VkCallScope vk_scope("vkCmdBindDescriptorSets");
        vkCmdBindDescriptorSets(vk, bindPoint, pipelineLayout->vk, setIndex, 1, &interfaceSet->vk, 0, nullptr);
    }

    // VulkanCommandFence

    VulkanCommandFence::VulkanCommandFence(VulkanDevice *device) {
        assert(device != nullptr);

        this->device = device;

        VkFenceCreateInfo fenceInfo = {};
        fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;

        VkResult res = vkCreateFence(device->vk, &fenceInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkCreateFence failed with error code 0x%X.", res);
            return;
        }
    }

    VulkanCommandFence::~VulkanCommandFence() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroyFence(device->vk, vk, nullptr);
        }
    }

    // VulkanCommandSemaphore

    VulkanCommandSemaphore::VulkanCommandSemaphore(VulkanDevice *device) {
        assert(device != nullptr);

        this->device = device;

        VkSemaphoreCreateInfo semaphoreInfo = {};
        semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

        VkResult res = vkCreateSemaphore(device->vk, &semaphoreInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkCreateSemaphore failed with error code 0x%X.", res);
            return;
        }
    }

    VulkanCommandSemaphore::~VulkanCommandSemaphore() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroySemaphore(device->vk, vk, nullptr);
        }
    }

    // VulkanCommandQueue

    VulkanCommandQueue::VulkanCommandQueue(VulkanDevice *device, RenderCommandListType type) {
        assert(device != nullptr);
        assert(type != RenderCommandListType::UNKNOWN);

        this->device = device;
        this->type = type;

        familyIndex = device->queueFamilyIndices[toFamilyIndex(type)];
        device->queueFamilies[familyIndex].add(this);
    }

    VulkanCommandQueue::~VulkanCommandQueue() {
        device->queueFamilies[familyIndex].remove(this);
    }

    std::unique_ptr<RenderCommandList> VulkanCommandQueue::createCommandList() {
        return std::make_unique<VulkanCommandList>(this);
    }

    std::unique_ptr<RenderSwapChain> VulkanCommandQueue::createSwapChain(const RenderSwapChainDesc &desc) {
        return std::make_unique<VulkanSwapChain>(this, desc);
    }

    void VulkanCommandQueue::executeCommandLists(const RenderCommandList **commandLists, uint32_t commandListCount, RenderCommandSemaphore **waitSemaphores, uint32_t waitSemaphoreCount, RenderCommandSemaphore **signalSemaphores, uint32_t signalSemaphoreCount, RenderCommandFence *signalFence) {
        assert(commandLists != nullptr);
        assert(commandListCount > 0);

        thread_local std::vector<VkSemaphore> waitSemaphoreVector;
        thread_local std::vector<VkSemaphore> signalSemaphoreVector;
        thread_local std::vector<VkCommandBuffer> commandBuffers;
        waitSemaphoreVector.clear();
        signalSemaphoreVector.clear();
        commandBuffers.clear();

        for (uint32_t i = 0; i < waitSemaphoreCount; i++) {
            VulkanCommandSemaphore *interfaceSemaphore = static_cast<VulkanCommandSemaphore *>(waitSemaphores[i]);
            waitSemaphoreVector.emplace_back(interfaceSemaphore->vk);
        }

        for (uint32_t i = 0; i < signalSemaphoreCount; i++) {
            VulkanCommandSemaphore *interfaceSemaphore = static_cast<VulkanCommandSemaphore *>(signalSemaphores[i]);
            signalSemaphoreVector.emplace_back(interfaceSemaphore->vk);
        }

        for (uint32_t i = 0; i < commandListCount; i++) {
            assert(commandLists[i] != nullptr);

            const VulkanCommandList *interfaceCommandList = static_cast<const VulkanCommandList *>(commandLists[i]);
            commandBuffers.emplace_back(interfaceCommandList->vk);
        }

        VkSubmitInfo submitInfo = {};
        submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submitInfo.pCommandBuffers = commandBuffers.data();
        submitInfo.commandBufferCount = uint32_t(commandBuffers.size());

        const VkPipelineStageFlags waitStages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        if (!waitSemaphoreVector.empty()) {
            submitInfo.pWaitSemaphores = waitSemaphoreVector.data();
            submitInfo.waitSemaphoreCount = uint32_t(waitSemaphoreVector.size());
            submitInfo.pWaitDstStageMask = &waitStages;
        }

        if (!signalSemaphoreVector.empty()) {
            submitInfo.pSignalSemaphores = signalSemaphoreVector.data();
            submitInfo.signalSemaphoreCount = uint32_t(signalSemaphoreVector.size());
        }

        VkFence submitFence = VK_NULL_HANDLE;
        if (signalFence != nullptr) {
            VulkanCommandFence *interfaceFence = static_cast<VulkanCommandFence *>(signalFence);
            submitFence = interfaceFence->vk;
        }

        VkResult res;
        {
            const std::scoped_lock queueLock(*queue->mutex);
            VkCallScope vk_scope("vkQueueSubmit");
            res = vkQueueSubmit(queue->vk, 1, &submitInfo, submitFence);
        }

        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkQueueSubmit failed with error code 0x%X.", res);
            return;
        }
    }
    
    void VulkanCommandQueue::waitForCommandFence(RenderCommandFence *fence) {
        assert(fence != nullptr);

        VulkanCommandFence *interfaceFence = static_cast<VulkanCommandFence *>(fence);
        VkResult res;
        {
            VkCallScope vk_scope("vkWaitForFences");
            res = vkWaitForFences(device->vk, 1, &interfaceFence->vk, VK_TRUE, UINT64_MAX);
        }
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkWaitForFences failed with error code 0x%X.", res);
            return;
        }

        vkResetFences(device->vk, 1, &interfaceFence->vk);
    }

    // VulkanPool

    VulkanPool::VulkanPool(VulkanDevice *device, const RenderPoolDesc &desc) {
        assert(device != nullptr);

        this->device = device;

        VmaAllocationCreateInfo memoryInfo = {};
        switch (desc.heapType) {
        case RenderHeapType::DEFAULT:
            memoryInfo.preferredFlags |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
            break;
        case RenderHeapType::UPLOAD:
            memoryInfo.flags |= VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
            break;
        case RenderHeapType::READBACK:
            memoryInfo.flags |= VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
            break;
        default:
            assert(false && "Unknown heap type.");
            break;
        }

        uint32_t memoryTypeIndex = 0;
        VkResult res = vmaFindMemoryTypeIndex(device->allocator, UINT32_MAX, &memoryInfo, &memoryTypeIndex);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vmaFindMemoryTypeIndex failed with error code 0x%X.", res);
            return;
        }

        VmaPoolCreateInfo createInfo = {};
        createInfo.memoryTypeIndex = memoryTypeIndex;
        createInfo.minBlockCount = desc.minBlockCount;
        createInfo.maxBlockCount = desc.maxBlockCount;
        createInfo.flags |= desc.useLinearAlgorithm ? VMA_POOL_CREATE_LINEAR_ALGORITHM_BIT : 0;

        res = vmaCreatePool(device->allocator, &createInfo, &vk);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vmaCreatePool failed with error code 0x%X.", res);
            return;
        }
    }

    VulkanPool::~VulkanPool() {
        if (vk != VK_NULL_HANDLE) {
            vmaDestroyPool(device->allocator, vk);
        }
    }

    std::unique_ptr<RenderBuffer> VulkanPool::createBuffer(const RenderBufferDesc &desc) {
        return std::make_unique<VulkanBuffer>(device, this, desc);
    }

    std::unique_ptr<RenderTexture> VulkanPool::createTexture(const RenderTextureDesc &desc) {
        return std::make_unique<VulkanTexture>(device, this, desc);
    }
    
    // VulkanQueueFamily

    void VulkanQueueFamily::add(VulkanCommandQueue *virtualQueue) {
        assert(virtualQueue != nullptr);

        // Insert virtual queue into the queue with the least amount of virtual queues.
        uint32_t queueIndex = 0;
        uint32_t lowestCount = UINT_MAX;
        for (uint32_t i = 0; i < queues.size(); i++) {
            uint32_t virtualQueueCount = uint32_t(queues[i].virtualQueues.size());
            if (virtualQueueCount < lowestCount) {
                queueIndex = i;
                lowestCount = virtualQueueCount;
            }
        }

        if (queues[queueIndex].mutex == nullptr) {
            queues[queueIndex].mutex = std::make_unique<std::mutex>();
        }

        virtualQueue->queue = &queues[queueIndex];
        virtualQueue->queueIndex = queueIndex;
        queues[queueIndex].virtualQueues.insert(virtualQueue);
    }

    void VulkanQueueFamily::remove(VulkanCommandQueue *virtualQueue) {
        assert(virtualQueue != nullptr);

        queues[virtualQueue->queueIndex].virtualQueues.erase(virtualQueue);
    }

    // VulkanDevice
    
    VulkanDevice::VulkanDevice(VulkanInterface *renderInterface, const std::string &preferredDeviceName) {
        assert(renderInterface != nullptr);

        this->renderInterface = renderInterface;

        uint32_t deviceCount = 0;
        vkEnumeratePhysicalDevices(renderInterface->instance, &deviceCount, nullptr);
        if (deviceCount == 0) {
            logVulkanDiagnostic("Unable to find devices that support Vulkan.");
            return;
        }
        
        std::vector<VkPhysicalDevice> physicalDevices(deviceCount);
        vkEnumeratePhysicalDevices(renderInterface->instance, &deviceCount, physicalDevices.data());

        uint32_t currentDeviceTypeScore = 0;
        uint32_t deviceTypeScoreTable[] = {
            0,  // VK_PHYSICAL_DEVICE_TYPE_OTHER
            3,  // VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU
            4,  // VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
            2,  // VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU
            1   // VK_PHYSICAL_DEVICE_TYPE_CPU
        };

        for (uint32_t i = 0; i < deviceCount; i++) {
            VkPhysicalDeviceProperties deviceProperties;
            vkGetPhysicalDeviceProperties(physicalDevices[i], &deviceProperties);

            uint32_t deviceTypeIndex = deviceProperties.deviceType;
            if (deviceTypeIndex > 4) {
                continue;
            }

            std::string deviceName(deviceProperties.deviceName);
            uint32_t deviceTypeScore = deviceTypeScoreTable[deviceTypeIndex];
            bool preferDeviceTypeScore = (deviceTypeScore > currentDeviceTypeScore);
            bool preferUserChoice = preferredDeviceName == deviceName;
            bool preferOption = preferDeviceTypeScore || preferUserChoice;
            if (preferOption) {
                physicalDevice = physicalDevices[i];
                description.name = deviceName;
                description.type = toDeviceType(deviceProperties.deviceType);
                description.driverVersion = deviceProperties.driverVersion;
                description.vendor = RenderDeviceVendor(deviceProperties.vendorID);
                currentDeviceTypeScore = deviceTypeScore;

                if (preferUserChoice) {
                    break;
                }
            }
        }

        if (physicalDevice == VK_NULL_HANDLE) {
            logVulkanDiagnostic("Unable to find a device with the required features.");
            return;
        }

        // Check for extensions.
        uint32_t extensionCount;
        vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &extensionCount, nullptr);

        std::vector<VkExtensionProperties> availableExtensions(extensionCount);
        vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &extensionCount, availableExtensions.data());

        std::unordered_set<std::string> missingRequiredExtensions = RequiredDeviceExtensions;
        std::unordered_set<std::string> supportedOptionalExtensions;
#   if DLSS_ENABLED
        const std::unordered_set<std::string> dlssExtensions = DLSS::getRequiredDeviceExtensionsVulkan(this);
#   endif
        for (uint32_t i = 0; i < extensionCount; i++) {
            const std::string extensionName(availableExtensions[i].extensionName);
            missingRequiredExtensions.erase(extensionName);

            if (OptionalDeviceExtensions.find(extensionName) != OptionalDeviceExtensions.end()) {
                supportedOptionalExtensions.insert(extensionName);
            }
#       if DLSS_ENABLED
            else if (dlssExtensions.find(extensionName) != dlssExtensions.end()) {
                supportedOptionalExtensions.insert(extensionName);
            }
#       endif
        }
        
        if (!missingRequiredExtensions.empty()) {
            for (const std::string &extension : missingRequiredExtensions) {
                logVulkanDiagnostic("Missing required extension: %s.", extension.c_str());
            }

            logVulkanDiagnostic("Unable to create device. Required extensions are missing.");
            return;
        }

        // Store properties.
        vkGetPhysicalDeviceProperties(physicalDevice, &physicalDeviceProperties);
        effectiveApiVersion = std::min(renderInterface->appInfo.apiVersion, physicalDeviceProperties.apiVersion);

        // Check for supported features.
        void *featuresChain = nullptr;
        VkPhysicalDeviceVulkan13Features vulkan13Query = {};
        if (effectiveApiVersion >= VK_API_VERSION_1_3) {
            vulkan13Query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
            vulkan13Query.pNext = featuresChain;
            featuresChain = &vulkan13Query;
        }

        VkPhysicalDeviceShaderFloat16Int8Features float16Int8Query = {};
        if (effectiveApiVersion >= VK_API_VERSION_1_2) {
            float16Int8Query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES;
            float16Int8Query.pNext = featuresChain;
            featuresChain = &float16Int8Query;
        }

        VkPhysicalDeviceDescriptorIndexingFeatures indexingFeatures = {};
        const bool descriptorIndexingFound = supportedOptionalExtensions.find(VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME) != supportedOptionalExtensions.end();
        if (descriptorIndexingFound) {
            indexingFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES;
            indexingFeatures.pNext = featuresChain;
            featuresChain = &indexingFeatures;
        }

        VkPhysicalDeviceScalarBlockLayoutFeatures layoutFeatures = {};
        const bool scalarBlockLayoutFound = supportedOptionalExtensions.find(VK_EXT_SCALAR_BLOCK_LAYOUT_EXTENSION_NAME) != supportedOptionalExtensions.end();
        if (scalarBlockLayoutFound) {
            layoutFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES;
            layoutFeatures.pNext = featuresChain;
            featuresChain = &layoutFeatures;
        }

        VkPhysicalDevicePresentIdFeaturesKHR presentIdFeatures = {};
        VkPhysicalDevicePresentWaitFeaturesKHR presentWaitFeatures = {};
        const bool presentWaitFound = supportedOptionalExtensions.find(VK_KHR_PRESENT_ID_EXTENSION_NAME) != supportedOptionalExtensions.end() && supportedOptionalExtensions.find(VK_KHR_PRESENT_WAIT_EXTENSION_NAME) != supportedOptionalExtensions.end();
        if (presentWaitFound) {
            presentIdFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR;
            presentIdFeatures.pNext = featuresChain;
            featuresChain = &presentIdFeatures;

            presentWaitFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR;
            presentWaitFeatures.pNext = featuresChain;
            featuresChain = &presentWaitFeatures;
        }

        VkPhysicalDeviceRobustness2FeaturesEXT robustnessFeatures = {};
        const bool robustnessFound = supportedOptionalExtensions.find(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME) != supportedOptionalExtensions.end();
        if (robustnessFound) {
            robustnessFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT;
            robustnessFeatures.pNext = featuresChain;
            featuresChain = &robustnessFeatures;
        }

        VkPhysicalDeviceFragmentShadingRateFeaturesKHR fsrFeatures = {};
        const bool fsrFound = supportedOptionalExtensions.find(VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME) != supportedOptionalExtensions.end();
        if (fsrFound) {
            fsrFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR;
            fsrFeatures.pNext = featuresChain;
            featuresChain = &fsrFeatures;
        }

        VkPhysicalDeviceBufferDeviceAddressFeatures bufferDeviceAddressFeatures = {};
        const bool bufferDeviceAddressExtFound = supportedOptionalExtensions.find(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME) != supportedOptionalExtensions.end();
        const bool bufferDeviceAddressFound = bufferDeviceAddressExtFound || (physicalDeviceProperties.apiVersion >= VK_API_VERSION_1_2);
        if (bufferDeviceAddressFound) {
            bufferDeviceAddressFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES;
            bufferDeviceAddressFeatures.pNext = featuresChain;
            featuresChain = &bufferDeviceAddressFeatures;
        }

        VkPhysicalDevicePortabilitySubsetFeaturesKHR portabilityFeatures = {};
        const bool portabilityFound = supportedOptionalExtensions.find(VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME) != supportedOptionalExtensions.end();
        if (portabilityFound) {
            portabilityFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR;
            portabilityFeatures.pNext = featuresChain;
            featuresChain = &portabilityFeatures;
        }

        VkPhysicalDeviceRayTracingPipelineFeaturesKHR rayTracingPipelineFeatures = {};
        VkPhysicalDeviceAccelerationStructureFeaturesKHR accelerationStructureFeatures = {};
        const bool rayTracingFound = (supportedOptionalExtensions.find(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME) != supportedOptionalExtensions.end()) && (supportedOptionalExtensions.find(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) != supportedOptionalExtensions.end());
        if (rayTracingFound) {
            rayTracingPipelineFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR;
            rayTracingPipelineFeatures.pNext = featuresChain;
            featuresChain = &rayTracingPipelineFeatures;

            accelerationStructureFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
            accelerationStructureFeatures.pNext = featuresChain;
            featuresChain = &accelerationStructureFeatures;
        }

        VkPhysicalDeviceFeatures2 deviceFeatures = {};
        deviceFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        deviceFeatures.pNext = featuresChain;
        vkGetPhysicalDeviceFeatures2(physicalDevice, &deviceFeatures);

        // Check for properties.
        if (rayTracingFound) {
            rtPipelineProperties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR;

            VkPhysicalDeviceProperties2 deviceProperties2 = {};
            deviceProperties2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            deviceProperties2.pNext = &rtPipelineProperties;
            vkGetPhysicalDeviceProperties2(physicalDevice, &deviceProperties2);
        }

        const bool sampleLocationsFound = supportedOptionalExtensions.find(VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME) != supportedOptionalExtensions.end();
        if (sampleLocationsFound) {
            sampleLocationProperties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLE_LOCATIONS_PROPERTIES_EXT;

            VkPhysicalDeviceProperties2 deviceProperties2 = {};
            deviceProperties2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            deviceProperties2.pNext = &sampleLocationProperties;
            vkGetPhysicalDeviceProperties2(physicalDevice, &deviceProperties2);
        }

        // Build the device creation chain.
        void *createDeviceChain = nullptr;
        // Enable only the specific Vulkan 1.3 and float16 features needed by optional backends
        // (ZeroFG), never unrelated 1.3 toggles that could alter driver behavior.
        VkPhysicalDeviceVulkan13Features vulkan13Enable = {};
        const bool wantVulkan13Sync2 = (effectiveApiVersion >= VK_API_VERSION_1_3) && (vulkan13Query.synchronization2 == VK_TRUE);
        const bool wantVulkan13Maint4 = (effectiveApiVersion >= VK_API_VERSION_1_3) && (vulkan13Query.maintenance4 == VK_TRUE);
        if (wantVulkan13Sync2 || wantVulkan13Maint4) {
            vulkan13Enable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
            vulkan13Enable.synchronization2 = wantVulkan13Sync2 ? VK_TRUE : VK_FALSE;
            vulkan13Enable.maintenance4 = wantVulkan13Maint4 ? VK_TRUE : VK_FALSE;
            vulkan13Enable.pNext = createDeviceChain;
            createDeviceChain = &vulkan13Enable;
        }

        VkPhysicalDeviceShaderFloat16Int8Features float16Int8Enable = {};
        const bool wantShaderFloat16 = (effectiveApiVersion >= VK_API_VERSION_1_2) && (float16Int8Query.shaderFloat16 == VK_TRUE);
        if (wantShaderFloat16) {
            float16Int8Enable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES;
            float16Int8Enable.shaderFloat16 = VK_TRUE;
            float16Int8Enable.pNext = createDeviceChain;
            createDeviceChain = &float16Int8Enable;
        }

        // Read-only subgroup properties for ZeroFG's capability handshake.
        subgroupProperties = {};
        subgroupProperties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES;
        subgroupMinSize = 0;
        subgroupMaxSize = 0;
        maxComputeWorkgroupSubgroups = 0;
        requiredSubgroupSizeStages = 0;
        if (effectiveApiVersion >= VK_API_VERSION_1_1) {
            VkPhysicalDeviceSubgroupSizeControlProperties subgroupSizeCtrlProps = {};
            VkPhysicalDeviceProperties2 subgroupProps2 = {};
            subgroupProps2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            subgroupProps2.pNext = &subgroupProperties;
            if (effectiveApiVersion >= VK_API_VERSION_1_3) {
                subgroupSizeCtrlProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES;
                subgroupProperties.pNext = &subgroupSizeCtrlProps;
            }
            vkGetPhysicalDeviceProperties2(physicalDevice, &subgroupProps2);
            subgroupProperties.pNext = nullptr;
            if (effectiveApiVersion >= VK_API_VERSION_1_3) {
                subgroupMinSize = subgroupSizeCtrlProps.minSubgroupSize;
                subgroupMaxSize = subgroupSizeCtrlProps.maxSubgroupSize;
                maxComputeWorkgroupSubgroups = subgroupSizeCtrlProps.maxComputeWorkgroupSubgroups;
                requiredSubgroupSizeStages = subgroupSizeCtrlProps.requiredSubgroupSizeStages;
            }
        }

        const bool rayTracingSupported = rayTracingPipelineFeatures.rayTracingPipeline && accelerationStructureFeatures.accelerationStructure;
        if (rayTracingSupported) {
            rayTracingPipelineFeatures.pNext = createDeviceChain;
            createDeviceChain = &rayTracingPipelineFeatures;

            accelerationStructureFeatures.pNext = createDeviceChain;
            createDeviceChain = &accelerationStructureFeatures;
        }

        descriptorIndexingSupported = indexingFeatures.descriptorBindingPartiallyBound && indexingFeatures.descriptorBindingVariableDescriptorCount && indexingFeatures.runtimeDescriptorArray;
        descriptorSampledImageUpdateAfterBindSupported =
            descriptorIndexingSupported && (indexingFeatures.descriptorBindingSampledImageUpdateAfterBind == VK_TRUE);
        if (descriptorIndexingSupported) {
            indexingFeatures.pNext = createDeviceChain;
            createDeviceChain = &indexingFeatures;
        }

        // WoS port: query descriptor indexing limits so devices with lower bindless caps
        // (e.g. stock Adreno 613/618 and older Mali-G77) clamp descriptor sets safely instead of
        // crashing in vkCreatePipelineLayout or failing every guest-draw vkCreateGraphicsPipelines.
        VkPhysicalDeviceDescriptorIndexingProperties indexingProperties = {};
        indexingProperties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES;
        if (descriptorIndexingFound || physicalDeviceProperties.apiVersion >= VK_API_VERSION_1_2) {
            VkPhysicalDeviceProperties2 deviceProperties2 = {};
            deviceProperties2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            deviceProperties2.pNext = &indexingProperties;
            vkGetPhysicalDeviceProperties2(physicalDevice, &deviceProperties2);
        }
        maxBoundDescriptorSets = physicalDeviceProperties.limits.maxBoundDescriptorSets;
        samplerUpdateAfterBindSupported =
            descriptorSampledImageUpdateAfterBindSupported &&
            indexingProperties.maxDescriptorSetUpdateAfterBindSamplers >= 32u &&
            indexingProperties.maxPerStageDescriptorUpdateAfterBindSamplers >= 32u;

        // WoS port: probe VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT for the 12 optional *_USCALED /
        // *_SSCALED formats used by fix58 integer vertex fetches.
        static const VkFormat kScaledVertexFormats[12] = {
            VK_FORMAT_R8G8B8A8_USCALED, VK_FORMAT_R8G8B8A8_SSCALED,
            VK_FORMAT_R8G8_USCALED,     VK_FORMAT_R8G8_SSCALED,
            VK_FORMAT_R8_USCALED,       VK_FORMAT_R8_SSCALED,
            VK_FORMAT_R16G16B16A16_USCALED, VK_FORMAT_R16G16B16A16_SSCALED,
            VK_FORMAT_R16G16_USCALED,   VK_FORMAT_R16G16_SSCALED,
            VK_FORMAT_R16_USCALED,      VK_FORMAT_R16_SSCALED,
        };
        scaledVertexFormatMask = 0;
        for (uint32_t i = 0; i < 12; i++) {
            VkFormatProperties props = {};
            vkGetPhysicalDeviceFormatProperties(physicalDevice, kScaledVertexFormats[i], &props);
            if ((props.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) != 0) {
                scaledVertexFormatMask |= (1u << i);
            }
        }

        const bool scalarBlockLayoutSupported = layoutFeatures.scalarBlockLayout;
        if (scalarBlockLayoutSupported) {
            layoutFeatures.pNext = createDeviceChain;
            createDeviceChain = &layoutFeatures;
        }

        const bool presentWaitSupported = presentIdFeatures.presentId && presentWaitFeatures.presentWait;
        if (presentWaitSupported) {
            presentIdFeatures.pNext = createDeviceChain;
            createDeviceChain = &presentIdFeatures;

            presentWaitFeatures.pNext = createDeviceChain;
            createDeviceChain = &presentWaitFeatures;
        }

        nullDescriptorSupported = robustnessFeatures.nullDescriptor;
        if (nullDescriptorSupported) {
            robustnessFeatures.pNext = createDeviceChain;
            createDeviceChain = &robustnessFeatures;
        }

        // Disable pipeline VRS by default on Qualcomm Adreno (0x5143): menu (full 8+z) renders fine
        // while New Game (full 16f+z, the only pass emitting 2x1/2x2 VRS) went black on Adreno 750.
        // Mali-G720 (0x13B5) keeps VRS enabled.
        const bool is_adreno = (physicalDeviceProperties.vendorID == 0x5143);
#if defined(__ANDROID__)
        const bool is_stock_adreno = is_adreno && !isAndroidCustomDriverActive();
#else
        const bool is_stock_adreno = is_adreno;
#endif
        // WoS port: only the proven stock Adreno 618 GLNext crash driver (vendor 0x5143,
        // device 0x6010800, driver 0x801f6000) keeps explicit depth LOAD/STORE. Other stock
        // Adreno devices (e.g. Adreno 735) need VK_EXT_load_store_op_none: explicit LOAD/STORE
        // on UBWC/tile-memory depth attachments renders the gameplay full 16f target black
        // (verified A/B in device logs: load_store_none=0 -> all-zero probe, =1 -> non-black).
        const bool is_stock_adreno_618_crash_driver =
            is_stock_adreno && physicalDeviceProperties.deviceID == 0x6010800 &&
            physicalDeviceProperties.driverVersion == 0x801f6000;
        fragmentShadingRateSupported =
            !is_adreno && fsrFound && (fsrFeatures.pipelineFragmentShadingRate == VK_TRUE);
        if (fragmentShadingRateSupported) {
            fsrFeatures.primitiveFragmentShadingRate = VK_FALSE;
            fsrFeatures.attachmentFragmentShadingRate = VK_FALSE;
            fsrFeatures.pNext = createDeviceChain;
            createDeviceChain = &fsrFeatures;
        }

        const bool bufferDeviceAddressSupported = bufferDeviceAddressFeatures.bufferDeviceAddress;
        if (bufferDeviceAddressSupported) {
            bufferDeviceAddressFeatures.pNext = createDeviceChain;
            createDeviceChain = &bufferDeviceAddressFeatures;
        }
        
        if (portabilityFound) {
            portabilityFeatures.pNext = createDeviceChain;
            createDeviceChain = &portabilityFeatures;
        }

        // Retrieve the information for the queue families.
        uint32_t queueFamilyCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &queueFamilyCount, nullptr);

        std::vector<VkQueueFamilyProperties> queueFamilyProperties(queueFamilyCount);
        std::vector<bool> queueFamilyUsed(queueFamilyCount, false);
        vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &queueFamilyCount, queueFamilyProperties.data());

        auto pickFamilyQueue = [&](RenderCommandListType type, VkQueueFlags flags) {
            uint32_t familyIndex = 0;
            uint32_t familySetBits = sizeof(uint32_t) * 8;
            uint32_t familyQueueCount = 0;
            bool familyUsed = false;
            for (uint32_t i = 0; i < queueFamilyCount; i++) {
                const VkQueueFamilyProperties &props = queueFamilyProperties[i];

                // The family queue flags must contain all the flags required by the command list type.
                if ((props.queueFlags & flags) != flags) {
                    continue;
                }

                // Prefer picking the queues with the least amount of bits set that match the mask we're looking for.
                // If the queue families have matching capabilities but one is already used, prefer the unused one.
                uint32_t setBits = numberOfSetBits(props.queueFlags);
                bool used = queueFamilyUsed[i];
                if ((setBits < familySetBits) || ((setBits == familySetBits) && ((props.queueCount > familyQueueCount) || (familyUsed && !used)))) {
                    familyIndex = i;
                    familySetBits = setBits;
                    familyQueueCount = props.queueCount;
                    familyUsed = used;
                }
            }

            queueFamilyIndices[toFamilyIndex(type)] = familyIndex;
            queueFamilyUsed[familyIndex] = true;
        };

        // Pick the family queues for each type of command list.
        pickFamilyQueue(RenderCommandListType::DIRECT, VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT);
        pickFamilyQueue(RenderCommandListType::COMPUTE, VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT);
        pickFamilyQueue(RenderCommandListType::COPY, VK_QUEUE_TRANSFER_BIT);

        // Create the struct to store the virtual queues.
        queueFamilies.resize(queueFamilyCount);

        // Create the logical device with the desired family queues.
        std::vector<VkDeviceQueueCreateInfo> queueCreateInfos;
        std::vector<float> queuePriorities(MaxQueuesPerFamilyCount, 1.0f);
        queueCreateInfos.reserve(queueFamilyCount);
        for (uint32_t i = 0; i < queueFamilyCount; i++) {
            if (queueFamilyUsed[i]) {
                VkDeviceQueueCreateInfo queueCreateInfo = {};
                queueCreateInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
                queueCreateInfo.queueCount = std::min(queueFamilyProperties[i].queueCount, MaxQueuesPerFamilyCount);
                queueCreateInfo.queueFamilyIndex = i;
                queueCreateInfo.pQueuePriorities = queuePriorities.data();
                queueCreateInfos.emplace_back(queueCreateInfo);
                queueFamilies[i].queues.resize(queueCreateInfo.queueCount);
            }
        }

        std::vector<const char *> enabledExtensions;
        for (const std::string &extension : RequiredDeviceExtensions) {
            enabledExtensions.push_back(extension.c_str());
        }

        for (const std::string &extension : supportedOptionalExtensions) {
            enabledExtensions.push_back(extension.c_str());
        }

        // Fill capabilities.
        capabilities.bcCompression = (deviceFeatures.features.textureCompressionBC != VK_FALSE);
        capabilities.astcCompression = (deviceFeatures.features.textureCompressionASTC_LDR != VK_FALSE);
        capabilities.etc2Compression = (deviceFeatures.features.textureCompressionETC2 != VK_FALSE);
        depthClampSupported = (deviceFeatures.features.depthClamp != VK_FALSE);
#if defined(__ANDROID__)
        // Disable robustBufferAccess on mobile tilers (Mali/Adreno) to eliminate per-fetch bounds checks.
        deviceFeatures.features.robustBufferAccess = VK_FALSE;
#endif
        VkDeviceCreateInfo createInfo = {};
        createInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        createInfo.pNext = createDeviceChain;
        createInfo.pQueueCreateInfos = queueCreateInfos.data();
        createInfo.queueCreateInfoCount = uint32_t(queueCreateInfos.size());
        createInfo.ppEnabledExtensionNames = enabledExtensions.data();
        createInfo.enabledExtensionCount = uint32_t(enabledExtensions.size());
        createInfo.pEnabledFeatures = &deviceFeatures.features;

        VkResult res = vkCreateDevice(physicalDevice, &createInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkCreateDevice failed with error code 0x%X.", res);
            return;
        }

        // Record features actually enabled on the logical VkDevice after vkCreateDevice succeeds.
        synchronization2Enabled = wantVulkan13Sync2;
        maintenance4Enabled = wantVulkan13Maint4;
        shaderFloat16Enabled = wantShaderFloat16;
        shaderStorageImageExtendedFormatsEnabled = (deviceFeatures.features.shaderStorageImageExtendedFormats != VK_FALSE);
        filterCubicEnabled =
            (supportedOptionalExtensions.find(VK_EXT_FILTER_CUBIC_EXTENSION_NAME) != supportedOptionalExtensions.end()) ||
            (supportedOptionalExtensions.find(VK_IMG_FILTER_CUBIC_EXTENSION_NAME) != supportedOptionalExtensions.end());

        // WoS port: volkLoadInstance() also loads device-level entry points through
        // vkGetInstanceProcAddr(), which returns non-null loader trampolines for functions the
        // device never enabled (e.g. core Vulkan 1.2 vkGetBufferDeviceAddress on a Vulkan 1.1
        // PowerVR device). Calling such a trampoline tail-branches to a null device dispatch and
        // crashes with PC 0. Reload every device command through vkGetDeviceProcAddr() now, so
        // unsupported/optional commands become null and are safely guarded at the call sites.
        volkLoadDevice(vk);

        for (uint32_t i = 0; i < queueFamilyCount; i++) {
            for (uint32_t j = 0; j < queueFamilies[i].queues.size(); j++) {
                vkGetDeviceQueue(vk, i, j, &queueFamilies[i].queues[j].vk);
            }
        }

        VmaVulkanFunctions vmaFunctions = {};
        vmaFunctions.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
        vmaFunctions.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
        vmaFunctions.vkAllocateMemory = vkAllocateMemory;
        vmaFunctions.vkBindBufferMemory = vkBindBufferMemory;
        vmaFunctions.vkBindImageMemory = vkBindImageMemory;
        vmaFunctions.vkCreateBuffer = vkCreateBuffer;
        vmaFunctions.vkCreateImage = vkCreateImage;
        vmaFunctions.vkDestroyBuffer = vkDestroyBuffer;
        vmaFunctions.vkDestroyImage = vkDestroyImage;
        vmaFunctions.vkFlushMappedMemoryRanges = vkFlushMappedMemoryRanges;
        vmaFunctions.vkFreeMemory = vkFreeMemory;
        vmaFunctions.vkGetBufferMemoryRequirements = vkGetBufferMemoryRequirements;
        vmaFunctions.vkGetImageMemoryRequirements = vkGetImageMemoryRequirements;
        vmaFunctions.vkGetPhysicalDeviceMemoryProperties = vkGetPhysicalDeviceMemoryProperties;
        vmaFunctions.vkGetPhysicalDeviceProperties = vkGetPhysicalDeviceProperties;
        vmaFunctions.vkInvalidateMappedMemoryRanges = vkInvalidateMappedMemoryRanges;
        vmaFunctions.vkMapMemory = vkMapMemory;
        vmaFunctions.vkUnmapMemory = vkUnmapMemory;
        vmaFunctions.vkCmdCopyBuffer = vkCmdCopyBuffer;

        VmaAllocatorCreateInfo allocatorInfo = {};
        allocatorInfo.flags |= bufferDeviceAddressSupported ? VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT : 0;
        allocatorInfo.physicalDevice = physicalDevice;
        allocatorInfo.device = vk;
        allocatorInfo.pVulkanFunctions = &vmaFunctions;
        allocatorInfo.instance = renderInterface->instance;
        allocatorInfo.vulkanApiVersion = effectiveApiVersion;

        res = vmaCreateAllocator(&allocatorInfo, &allocator);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vmaCreateAllocator failed with error code 0x%X.", res);
            release();
            return;
        }

        // Find the biggest device local memory available on the device.
        VkDeviceSize memoryHeapSize = 0;
        const VkPhysicalDeviceMemoryProperties *memoryProps = nullptr;
        vmaGetMemoryProperties(allocator, &memoryProps);

        constexpr VkMemoryPropertyFlags uploadHeapPropertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        bool hasHostVisibleDeviceLocalMemory = false;
        for (uint32_t i = 0; i < memoryProps->memoryTypeCount; i++) {
            if ((memoryProps->memoryTypes[i].propertyFlags & uploadHeapPropertyFlags) == uploadHeapPropertyFlags) {
                hasHostVisibleDeviceLocalMemory = true;
            }
        }

        for (uint32_t i = 0; i < memoryProps->memoryHeapCount; i++) {
            if (memoryProps->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
                memoryHeapSize = std::max(memoryProps->memoryHeaps[i].size, memoryHeapSize);
            }
        }

        // Fill description.
        description.dedicatedVideoMemory = memoryHeapSize;

        // Fill capabilities.
        capabilities.geometryShader = deviceFeatures.features.geometryShader;
        capabilities.bcCompression = (capabilities.bcCompression || deviceFeatures.features.textureCompressionBC != VK_FALSE);
        capabilities.astcCompression = (capabilities.astcCompression || deviceFeatures.features.textureCompressionASTC_LDR != VK_FALSE);
        capabilities.etc2Compression = (capabilities.etc2Compression || deviceFeatures.features.textureCompressionETC2 != VK_FALSE);
        capabilities.raytracing = rayTracingSupported;
        capabilities.raytracingStateUpdate = false;
        capabilities.sampleLocations = (sampleLocationProperties.sampleLocationSampleCounts != 0);
        capabilities.resolveRegion = true;
        capabilities.resolveModes = false;
        capabilities.descriptorIndexing = descriptorIndexingSupported;
        capabilities.descriptorUpdateAfterBind = descriptorSampledImageUpdateAfterBindSupported;
        // Guest pipeline layout uses 4 sets: 0=tex, 1=dynamic SSBOs (or 1-slot dummy), 2=tex, 3=samplers.
        if (descriptorIndexingSupported) {
            const uint32_t perStageLimit = descriptorSampledImageUpdateAfterBindSupported &&
                                                   indexingProperties.maxPerStageDescriptorUpdateAfterBindSampledImages > 0
                                               ? indexingProperties.maxPerStageDescriptorUpdateAfterBindSampledImages
                                               : physicalDeviceProperties.limits.maxPerStageDescriptorSampledImages;
            const uint32_t perSetLimit = descriptorSampledImageUpdateAfterBindSupported &&
                                                 indexingProperties.maxDescriptorSetUpdateAfterBindSampledImages > 0
                                             ? indexingProperties.maxDescriptorSetUpdateAfterBindSampledImages
                                             : physicalDeviceProperties.limits.maxDescriptorSetSampledImages;
            const uint32_t safePerSet = std::min(perSetLimit, perStageLimit / 2u);
            capabilities.maxBindlessTextures = safePerSet > 0 ? safePerSet : 1u;
        } else {
            const uint32_t perStageLimit = physicalDeviceProperties.limits.maxPerStageDescriptorSampledImages;
            const uint32_t perSetLimit = physicalDeviceProperties.limits.maxDescriptorSetSampledImages;
            const uint32_t safePerSet = std::min(perSetLimit, perStageLimit / 2u);
            capabilities.maxBindlessTextures = std::min(safePerSet, 4096u);
            if (capabilities.maxBindlessTextures == 0) {
                capabilities.maxBindlessTextures = 1u;
            }
        }
        {
            const uint32_t samplerSetLimit =
                samplerUpdateAfterBindSupported && indexingProperties.maxDescriptorSetUpdateAfterBindSamplers > 0
                    ? indexingProperties.maxDescriptorSetUpdateAfterBindSamplers
                    : physicalDeviceProperties.limits.maxDescriptorSetSamplers;
            const uint32_t samplerStageLimit =
                samplerUpdateAfterBindSupported && indexingProperties.maxPerStageDescriptorUpdateAfterBindSamplers > 0
                    ? indexingProperties.maxPerStageDescriptorUpdateAfterBindSamplers
                    : physicalDeviceProperties.limits.maxPerStageDescriptorSamplers;
            const uint32_t safeSamplers = std::min(samplerSetLimit, samplerStageLimit);
            capabilities.maxBindlessSamplers = std::min(safeSamplers, 512u);
            if (capabilities.maxBindlessSamplers == 0) {
                capabilities.maxBindlessSamplers = 1u;
            }
        }
        capabilities.minStorageBufferOffsetAlignment = static_cast<uint32_t>(
            std::max<VkDeviceSize>(1, physicalDeviceProperties.limits.minStorageBufferOffsetAlignment));
        capabilities.scalarBlockLayout = scalarBlockLayoutSupported;
        capabilities.scaledVertexFormatMask = scaledVertexFormatMask;
        capabilities.bufferDeviceAddress = bufferDeviceAddressSupported;
        capabilities.shaderInt64 = (deviceFeatures.features.shaderInt64 == VK_TRUE);
        capabilities.samplerMirrorClampToEdge = supportedOptionalExtensions.find(VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME) != supportedOptionalExtensions.end();
        capabilities.presentWait = presentWaitSupported;
        capabilities.displayTiming = supportedOptionalExtensions.find(VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME) != supportedOptionalExtensions.end();
        capabilities.maxTextureSize = physicalDeviceProperties.limits.maxImageDimension2D;
        capabilities.preferHDR = memoryHeapSize > (512 * 1024 * 1024);
        capabilities.dynamicDepthBias = true;
        capabilities.queryPools = true;
        capabilities.uma = (description.type == RenderDeviceType::INTEGRATED) && hasHostVisibleDeviceLocalMemory;
        capabilities.gpuUploadHeap = capabilities.uma;

#   if defined(__APPLE__)
        // MoltenVK supports triangle fans but does so via compute shaders to translate to lists, since it has to
        // support all cases including indirect draw. This results in renderpass restarts that can harm performance,
        // so force disable native triangle fan support and rely on the game to emulate fans if needed.
        capabilities.triangleFan = false;
#   else
        capabilities.triangleFan = true;
#   endif

        // Fill Vulkan-only capabilities.
        // WoS port: keep VK_EXT_load_store_op_none on stock Adreno except the exact 618 crash
        // driver, and disable it on Valhall Gen 1 / Bifrost budget Mali (G57/G52/G51/G31) where
        // HUD/minimap flicker with LOAD_OP_NONE/DONT_CARE tile-cache reuse was observed (064.log).
        const bool is_budget_mali_valhall =
            physicalDeviceProperties.vendorID == kVendorArmMali &&
            (physicalDeviceProperties.deviceID == 0x90930010u ||
             std::strstr(physicalDeviceProperties.deviceName, "Mali-G57") != nullptr ||
             std::strstr(physicalDeviceProperties.deviceName, "Mali-G52") != nullptr ||
             std::strstr(physicalDeviceProperties.deviceName, "Mali-G51") != nullptr ||
             std::strstr(physicalDeviceProperties.deviceName, "Mali-G31") != nullptr);
        loadStoreOpNoneSupported =
            !is_stock_adreno_618_crash_driver && !is_budget_mali_valhall &&
            supportedOptionalExtensions.find(VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME) != supportedOptionalExtensions.end();
        if (fragmentShadingRateSupported) {
            cmdSetFragmentShadingRateKHR = reinterpret_cast<PFN_vkCmdSetFragmentShadingRateKHR>(
                vkGetDeviceProcAddr(vk, "vkCmdSetFragmentShadingRateKHR"));
            if (!cmdSetFragmentShadingRateKHR) {
                fragmentShadingRateSupported = false;
            }
        }

        if (!nullDescriptorSupported) {
            nullBuffer = createBuffer(RenderBufferDesc::DefaultBuffer(16, RenderBufferFlag::VERTEX));
        }

#if defined(__ANDROID__)
        logVulkanDiagnostic(
            "[vk-caps] vendor=0x%x device=0x%x driver=0x%x api=%u.%u maxSets=%u "
            "maxSampled=%u/%u maxSamplers=%u/%u maxUabSamplers=%u/%u "
            "maxDynSSBO=%u maxSSBORange=%u minSSBOAlign=%u descIdx=%d uab=%d samplerUab=%d "
            "bda=%d int64=%d dynIdx=%d scalar=%d",
            physicalDeviceProperties.vendorID, physicalDeviceProperties.deviceID,
            physicalDeviceProperties.driverVersion,
            VK_VERSION_MAJOR(physicalDeviceProperties.apiVersion),
            VK_VERSION_MINOR(physicalDeviceProperties.apiVersion),
            maxBoundDescriptorSets,
            physicalDeviceProperties.limits.maxDescriptorSetSampledImages,
            physicalDeviceProperties.limits.maxPerStageDescriptorSampledImages,
            physicalDeviceProperties.limits.maxDescriptorSetSamplers,
            physicalDeviceProperties.limits.maxPerStageDescriptorSamplers,
            indexingProperties.maxDescriptorSetUpdateAfterBindSamplers,
            indexingProperties.maxPerStageDescriptorUpdateAfterBindSamplers,
            physicalDeviceProperties.limits.maxDescriptorSetStorageBuffersDynamic,
            physicalDeviceProperties.limits.maxStorageBufferRange,
            capabilities.minStorageBufferOffsetAlignment,
            descriptorIndexingSupported ? 1 : 0,
            descriptorSampledImageUpdateAfterBindSupported ? 1 : 0,
            samplerUpdateAfterBindSupported ? 1 : 0,
            bufferDeviceAddressSupported ? 1 : 0,
            capabilities.shaderInt64 ? 1 : 0,
            deviceFeatures.features.shaderSampledImageArrayDynamicIndexing ? 1 : 0,
            scalarBlockLayoutSupported ? 1 : 0);
#endif
        if (is_adreno) {
            bool anyHostCoherent = false;
            for (uint32_t i = 0; i < memoryProps->memoryTypeCount; i++) {
                const VkMemoryPropertyFlags flags = memoryProps->memoryTypes[i].propertyFlags;
                if ((flags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                    (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
                    anyHostCoherent = true;
                    break;
                }
            }
            const bool depthClipCtrl =
                supportedOptionalExtensions.find(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME) !=
                supportedOptionalExtensions.end();
            logVulkanDiagnostic(
                "[adreno-diag] device=0x%x driver=0x%x custom=%d hostCoherent=%d bindless=%u "
                "updateAfterBind=%d loadStoreNone=%d",
                physicalDeviceProperties.deviceID, physicalDeviceProperties.driverVersion,
#if defined(__ANDROID__)
                isAndroidCustomDriverActive() ? 1 : 0,
#else
                0,
#endif
                anyHostCoherent ? 1 : 0, capabilities.maxBindlessTextures,
                descriptorSampledImageUpdateAfterBindSupported ? 1 : 0,
                loadStoreOpNoneSupported ? 1 : 0);
            logVulkanDiagnostic(
                "[adreno-diag] depthClipCtrl=%d vrs=%d nullDesc=%d scalarLayout=%d scaledVtxMask=0x%x",
                depthClipCtrl ? 1 : 0, fragmentShadingRateSupported ? 1 : 0,
                nullDescriptorSupported ? 1 : 0, scalarBlockLayoutSupported ? 1 : 0,
                scaledVertexFormatMask);
            logVulkanDiagnostic(
                "[adreno-diag] api=%u.%u maxSets=%u maxPerStageRes=%u maxPush=%u bda=%d bdaExt=%d "
                "int64=%d dynIdx=%d depthClamp=%d indepBlend=%d",
                VK_VERSION_MAJOR(physicalDeviceProperties.apiVersion),
                VK_VERSION_MINOR(physicalDeviceProperties.apiVersion),
                physicalDeviceProperties.limits.maxBoundDescriptorSets,
                physicalDeviceProperties.limits.maxPerStageResources,
                physicalDeviceProperties.limits.maxPushConstantsSize,
                bufferDeviceAddressSupported ? 1 : 0,
                bufferDeviceAddressExtFound ? 1 : 0,
                deviceFeatures.features.shaderInt64 ? 1 : 0,
                deviceFeatures.features.shaderSampledImageArrayDynamicIndexing ? 1 : 0,
                depthClampSupported ? 1 : 0,
                deviceFeatures.features.independentBlend ? 1 : 0);
        }

        VkPipelineCacheCreateInfo cacheInfo = {};
        cacheInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
        VkResult cacheRes = vkCreatePipelineCache(vk, &cacheInfo, nullptr, &pipelineCache);
        if (cacheRes != VK_SUCCESS) {
            logVulkanDiagnostic("vkCreatePipelineCache failed with error code 0x%X.", cacheRes);
            pipelineCache = VK_NULL_HANDLE;
        }
    }

    VulkanDevice::~VulkanDevice() {
        release();
    }

    bool VulkanDevice::supportsScaledVertexFormat(VkFormat format) const {
        switch (format) {
        case VK_FORMAT_R8G8B8A8_USCALED: return (scaledVertexFormatMask & (1u << 0)) != 0;
        case VK_FORMAT_R8G8B8A8_SSCALED: return (scaledVertexFormatMask & (1u << 1)) != 0;
        case VK_FORMAT_R8G8_USCALED: return (scaledVertexFormatMask & (1u << 2)) != 0;
        case VK_FORMAT_R8G8_SSCALED: return (scaledVertexFormatMask & (1u << 3)) != 0;
        case VK_FORMAT_R8_USCALED: return (scaledVertexFormatMask & (1u << 4)) != 0;
        case VK_FORMAT_R8_SSCALED: return (scaledVertexFormatMask & (1u << 5)) != 0;
        case VK_FORMAT_R16G16B16A16_USCALED: return (scaledVertexFormatMask & (1u << 6)) != 0;
        case VK_FORMAT_R16G16B16A16_SSCALED: return (scaledVertexFormatMask & (1u << 7)) != 0;
        case VK_FORMAT_R16G16_USCALED: return (scaledVertexFormatMask & (1u << 8)) != 0;
        case VK_FORMAT_R16G16_SSCALED: return (scaledVertexFormatMask & (1u << 9)) != 0;
        case VK_FORMAT_R16_USCALED: return (scaledVertexFormatMask & (1u << 10)) != 0;
        case VK_FORMAT_R16_SSCALED: return (scaledVertexFormatMask & (1u << 11)) != 0;
        default: return false;
        }
    }

    std::unique_ptr<RenderDescriptorSet> VulkanDevice::createDescriptorSet(const RenderDescriptorSetDesc &desc) {
        std::unique_ptr<VulkanDescriptorSet> set = std::make_unique<VulkanDescriptorSet>(this, desc);
        return (set->vk != VK_NULL_HANDLE) ? std::move(set) : nullptr;
    }

    std::unique_ptr<RenderShader> VulkanDevice::createShader(const void *data, uint64_t size, const char *entryPointName, RenderShaderFormat format) {
        return std::make_unique<VulkanShader>(this, data, size, entryPointName, format);
    }

    std::unique_ptr<RenderSampler> VulkanDevice::createSampler(const RenderSamplerDesc &desc) {
        return std::make_unique<VulkanSampler>(this, desc);
    }

    std::unique_ptr<RenderPipeline> VulkanDevice::createComputePipeline(const RenderComputePipelineDesc &desc) {
        return std::make_unique<VulkanComputePipeline>(this, desc);
    }

    std::unique_ptr<RenderPipeline> VulkanDevice::createGraphicsPipeline(const RenderGraphicsPipelineDesc &desc) {
        return std::make_unique<VulkanGraphicsPipeline>(this, desc);
    }

    std::unique_ptr<RenderPipeline> VulkanDevice::createRaytracingPipeline(const RenderRaytracingPipelineDesc &desc, const RenderPipeline *previousPipeline) {
        return std::make_unique<VulkanRaytracingPipeline>(this, desc, previousPipeline);
    }

    std::unique_ptr<RenderCommandQueue> VulkanDevice::createCommandQueue(RenderCommandListType type) {
        return std::make_unique<VulkanCommandQueue>(this, type);
    }

    std::unique_ptr<RenderBuffer> VulkanDevice::createBuffer(const RenderBufferDesc &desc) {
        return std::make_unique<VulkanBuffer>(this, nullptr, desc);
    }

    std::unique_ptr<RenderTexture> VulkanDevice::createTexture(const RenderTextureDesc &desc) {
        return std::make_unique<VulkanTexture>(this, nullptr, desc);
    }

    std::unique_ptr<RenderAccelerationStructure> VulkanDevice::createAccelerationStructure(const RenderAccelerationStructureDesc &desc) {
        return std::make_unique<VulkanAccelerationStructure>(this, desc);
    }

    std::unique_ptr<RenderPool> VulkanDevice::createPool(const RenderPoolDesc &desc) {
        return std::make_unique<VulkanPool>(this, desc);
    }

    std::unique_ptr<RenderPipelineLayout> VulkanDevice::createPipelineLayout(const RenderPipelineLayoutDesc &desc) {
        std::unique_ptr<VulkanPipelineLayout> layout = std::make_unique<VulkanPipelineLayout>(this, desc);
        return (layout->vk != VK_NULL_HANDLE) ? std::move(layout) : nullptr;
    }

    std::unique_ptr<RenderCommandFence> VulkanDevice::createCommandFence() {
        return std::make_unique<VulkanCommandFence>(this);
    }

    std::unique_ptr<RenderCommandSemaphore> VulkanDevice::createCommandSemaphore() {
        return std::make_unique<VulkanCommandSemaphore>(this);
    }

    std::unique_ptr<RenderFramebuffer> VulkanDevice::createFramebuffer(const RenderFramebufferDesc &desc) {
        return std::make_unique<VulkanFramebuffer>(this, desc);
    }

    std::unique_ptr<RenderQueryPool> VulkanDevice::createQueryPool(uint32_t queryCount) {
        return std::make_unique<VulkanQueryPool>(this, queryCount);
    }

    void VulkanDevice::setBottomLevelASBuildInfo(RenderBottomLevelASBuildInfo &buildInfo, const RenderBottomLevelASMesh *meshes, uint32_t meshCount, bool preferFastBuild, bool preferFastTrace) {
        assert(meshes != nullptr);
        assert(meshCount > 0);

        uint32_t primitiveCount = 0;
        thread_local std::vector<uint32_t> geometryPrimitiveCounts;
        geometryPrimitiveCounts.resize(meshCount);

        buildInfo.buildData.resize(sizeof(VkAccelerationStructureGeometryKHR) * meshCount);
        VkAccelerationStructureGeometryKHR *geometries = reinterpret_cast<VkAccelerationStructureGeometryKHR *>(buildInfo.buildData.data());
        for (uint32_t i = 0; i < meshCount; i++) {
            const RenderBottomLevelASMesh &mesh = meshes[i];
            VkAccelerationStructureGeometryKHR &geometry = geometries[i];
            geometry = {};
            geometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
            geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
            geometry.flags = VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR;
            geometry.flags |= mesh.isOpaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0;

            const VulkanBuffer *interfaceVertexBuffer = static_cast<const VulkanBuffer *>(mesh.vertexBuffer.ref);
            const VulkanBuffer *interfaceIndexBuffer = static_cast<const VulkanBuffer *>(mesh.indexBuffer.ref);
            assert((interfaceIndexBuffer == nullptr) || ((interfaceIndexBuffer->desc.flags & RenderBufferFlag::ACCELERATION_STRUCTURE_INPUT) && "Acceleration structure input allowed on index buffer."));
            assert((interfaceVertexBuffer == nullptr) || ((interfaceVertexBuffer->desc.flags & RenderBufferFlag::ACCELERATION_STRUCTURE_INPUT) && "Acceleration structure input allowed on vertex buffer."));

            VkAccelerationStructureGeometryTrianglesDataKHR &triangles = geometry.geometry.triangles;
            triangles = {};
            triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
            triangles.vertexFormat = toVk(mesh.vertexFormat);
            triangles.vertexStride = mesh.vertexStride;
            triangles.maxVertex = mesh.vertexCount - 1;

            if (interfaceVertexBuffer != nullptr) {
                VkBufferDeviceAddressInfo vertexAddressInfo = {};
                vertexAddressInfo.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
                vertexAddressInfo.buffer = interfaceVertexBuffer->vk;
                triangles.vertexData.deviceAddress = getBufferDeviceAddressVk(vk, &vertexAddressInfo) + mesh.vertexBuffer.offset;
            }

            if (interfaceIndexBuffer != nullptr) {
                triangles.indexType = toIndexType(mesh.indexFormat);

                VkBufferDeviceAddressInfo indexAddressInfo = {};
                indexAddressInfo.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
                indexAddressInfo.buffer = interfaceIndexBuffer->vk;
                triangles.indexData.deviceAddress = getBufferDeviceAddressVk(vk, &indexAddressInfo) + mesh.indexBuffer.offset;
                geometryPrimitiveCounts[i] = mesh.indexCount / 3;
            }
            else {
                triangles.indexType = VK_INDEX_TYPE_NONE_KHR;
                geometryPrimitiveCounts[i] = mesh.vertexCount / 3;
            }

            primitiveCount += geometryPrimitiveCounts[i];
        }

        VkAccelerationStructureBuildGeometryInfoKHR buildGeometryInfo = {};
        buildGeometryInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        buildGeometryInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        buildGeometryInfo.flags = toRTASBuildFlags(preferFastBuild, preferFastTrace);
        buildGeometryInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        buildGeometryInfo.pGeometries = geometries;
        buildGeometryInfo.geometryCount = meshCount;

        VkAccelerationStructureBuildSizesInfoKHR buildSizesInfo = {};
        buildSizesInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
        vkGetAccelerationStructureBuildSizesKHR(vk, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &buildGeometryInfo, geometryPrimitiveCounts.data(), &buildSizesInfo);

        buildInfo.meshCount = meshCount;
        buildInfo.primitiveCount = primitiveCount;
        buildInfo.preferFastBuild = preferFastBuild;
        buildInfo.preferFastTrace = preferFastTrace;
        buildInfo.scratchSize = roundUp(buildSizesInfo.buildScratchSize, AccelerationStructureBufferAlignment);
        buildInfo.accelerationStructureSize = roundUp(buildSizesInfo.accelerationStructureSize, AccelerationStructureBufferAlignment);
    }

    void VulkanDevice::setTopLevelASBuildInfo(RenderTopLevelASBuildInfo &buildInfo, const RenderTopLevelASInstance *instances, uint32_t instanceCount, bool preferFastBuild, bool preferFastTrace) {
        assert(instances != nullptr);
        assert(instanceCount > 0);

        // Build the instance data to be uploaded.
        buildInfo.instancesBufferData.resize(sizeof(VkAccelerationStructureInstanceKHR) * instanceCount, 0);
        VkAccelerationStructureInstanceKHR *bufferInstances = reinterpret_cast<VkAccelerationStructureInstanceKHR *>(buildInfo.instancesBufferData.data());
        for (uint32_t i = 0; i < instanceCount; i++) {
            const RenderTopLevelASInstance &instance = instances[i];
            const VulkanBuffer *interfaceBottomLevelAS = static_cast<const VulkanBuffer *>(instance.bottomLevelAS.ref);
            assert(interfaceBottomLevelAS != nullptr);

            VkAccelerationStructureInstanceKHR &bufferInstance = bufferInstances[i];
            bufferInstance.instanceCustomIndex = instance.instanceID;
            bufferInstance.mask = instance.instanceMask;
            bufferInstance.instanceShaderBindingTableRecordOffset = instance.instanceContributionToHitGroupIndex;
            bufferInstance.flags = instance.cullDisable ? VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR : 0;
            memcpy(bufferInstance.transform.matrix, instance.transform.m, sizeof(bufferInstance.transform.matrix));

            VkBufferDeviceAddressInfo blasAddressInfo = {};
            blasAddressInfo.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
            blasAddressInfo.buffer = interfaceBottomLevelAS->vk;
            bufferInstance.accelerationStructureReference = getBufferDeviceAddressVk(vk, &blasAddressInfo) + instance.bottomLevelAS.offset;
        }

        // Retrieve the size the TLAS will require.
        VkAccelerationStructureGeometryKHR topGeometry = {};
        topGeometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        topGeometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;

        VkAccelerationStructureGeometryInstancesDataKHR &instancesData = topGeometry.geometry.instances;
        instancesData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;

        VkAccelerationStructureBuildGeometryInfoKHR buildGeometryInfo = {};
        buildGeometryInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        buildGeometryInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        buildGeometryInfo.flags = toRTASBuildFlags(preferFastBuild, preferFastTrace);
        buildGeometryInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        buildGeometryInfo.pGeometries = &topGeometry;
        buildGeometryInfo.geometryCount = 1;

        VkAccelerationStructureBuildSizesInfoKHR buildSizesInfo = {};
        buildSizesInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
        vkGetAccelerationStructureBuildSizesKHR(vk, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &buildGeometryInfo, &instanceCount, &buildSizesInfo);

        buildInfo.instanceCount = instanceCount;
        buildInfo.preferFastBuild = preferFastBuild;
        buildInfo.preferFastTrace = preferFastTrace;
        buildInfo.scratchSize = roundUp(buildSizesInfo.buildScratchSize, AccelerationStructureBufferAlignment);
        buildInfo.accelerationStructureSize = roundUp(buildSizesInfo.accelerationStructureSize, AccelerationStructureBufferAlignment);
    }
    
    void VulkanDevice::setShaderBindingTableInfo(RenderShaderBindingTableInfo &tableInfo, const RenderShaderBindingGroups &groups, const RenderPipeline *pipeline, RenderDescriptorSet **descriptorSets, uint32_t descriptorSetCount) {
        assert(pipeline != nullptr);
        assert((descriptorSets != nullptr) && "Vulkan doesn't require descriptor sets, but they should be passed to keep consistency with D3D12.");

        const VulkanRaytracingPipeline *raytracingPipeline = static_cast<const VulkanRaytracingPipeline *>(pipeline);
        assert((raytracingPipeline->type == VulkanPipeline::Type::Raytracing) && "Only raytracing pipelines can be used to build shader binding tables.");
        assert((raytracingPipeline->descriptorSetCount <= descriptorSetCount) && "There must be enough descriptor sets available for the pipeline.");

        const uint32_t handleSize = rtPipelineProperties.shaderGroupHandleSize;
        thread_local std::vector<uint8_t> groupHandles;
        groupHandles.clear();
        groupHandles.resize(raytracingPipeline->groupCount * handleSize, 0);
        VkResult res = vkGetRayTracingShaderGroupHandlesKHR(vk, raytracingPipeline->vk, 0, raytracingPipeline->groupCount, groupHandles.size(), groupHandles.data());
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkGetRayTracingShaderGroupHandlesKHR failed with error code 0x%X.", res);
            return;
        }
        
        const uint32_t handleSizeAligned = roundUp(handleSize, rtPipelineProperties.shaderGroupHandleAlignment);
        const uint32_t regionAlignment = roundUp(handleSizeAligned, rtPipelineProperties.shaderGroupBaseAlignment);
        uint64_t tableSize = 0;

        auto setGroup = [&](RenderShaderBindingGroupInfo &groupInfo, const RenderShaderBindingGroup &renderGroup) {
            groupInfo.startIndex = 0;

            if (renderGroup.pipelineProgramsCount == 0) {
                groupInfo.stride = 0;
                groupInfo.offset = 0;
                groupInfo.size = 0;
            }
            else {
                groupInfo.stride = regionAlignment;
                groupInfo.offset = tableSize;
                groupInfo.size = groupInfo.stride * renderGroup.pipelineProgramsCount;
                tableSize += groupInfo.size;
            }
        };

        setGroup(tableInfo.groups.rayGen, groups.rayGen);
        setGroup(tableInfo.groups.miss, groups.miss);
        setGroup(tableInfo.groups.hitGroup, groups.hitGroup);
        setGroup(tableInfo.groups.callable, groups.callable);

        tableSize = roundUp(tableSize, ShaderBindingTableAlignment);
        tableInfo.tableBufferData.clear();
        tableInfo.tableBufferData.resize(tableSize, 0);

        auto copyGroupData = [&](RenderShaderBindingGroupInfo &groupInfo, const RenderShaderBindingGroup &renderGroup) {
            for (uint32_t i = 0; i < renderGroup.pipelineProgramsCount; i++) {
                const uint8_t *shaderId = groupHandles.data() + renderGroup.pipelinePrograms[i].programIndex * handleSize;
                const uint64_t tableOffset = groupInfo.offset + i * groupInfo.stride;
                memcpy(&tableInfo.tableBufferData[tableOffset], shaderId, handleSize);
            }
        };

        copyGroupData(tableInfo.groups.rayGen, groups.rayGen);
        copyGroupData(tableInfo.groups.miss, groups.miss);
        copyGroupData(tableInfo.groups.hitGroup, groups.hitGroup);
        copyGroupData(tableInfo.groups.callable, groups.callable);
    }

    const RenderDeviceCapabilities &VulkanDevice::getCapabilities() const {
        return capabilities;
    }

    const RenderDeviceDescription &VulkanDevice::getDescription() const {
        return description;
    }

    RenderSampleCounts VulkanDevice::getSampleCountsSupported(RenderFormat format) const {
        if (RenderFormatIsDepth(format)) {
            return RenderSampleCounts(physicalDeviceProperties.limits.framebufferDepthSampleCounts);
        }
        else {
            return RenderSampleCounts(physicalDeviceProperties.limits.framebufferColorSampleCounts);
        }
    }

    void VulkanDevice::release() {
        nullBuffer = nullptr; // force destruction before destroying allocator

        if (pipelineCache != VK_NULL_HANDLE && vk != VK_NULL_HANDLE) {
            vkDestroyPipelineCache(vk, pipelineCache, nullptr);
            pipelineCache = VK_NULL_HANDLE;
        }

        if (allocator != VK_NULL_HANDLE) {
            vmaDestroyAllocator(allocator);
            allocator = VK_NULL_HANDLE;
        }

        if (vk != VK_NULL_HANDLE) {
            vkDestroyDevice(vk, nullptr);
            vk = VK_NULL_HANDLE;
        }
    }

    bool VulkanDevice::isValid() const {
        return vk != nullptr;
    }

    bool VulkanDevice::beginCapture() {
        assert(false && "Captures are not currently implemented in Vulkan.");
        return false;
    }

    bool VulkanDevice::endCapture() {
        assert(false && "Captures are not currently implemented in Vulkan.");
        return false;
    }

    bool VulkanDevice::loadPipelineCache(const std::string &path) {
        std::lock_guard<std::mutex> lock(pipelineCacheMutex);
        if (vk == VK_NULL_HANDLE || path.empty()) {
            return false;
        }

        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (!in) {
            return false;
        }

        const std::streamsize rawSize = in.tellg();
        if (rawSize < static_cast<std::streamsize>(sizeof(VkPipelineCacheHeaderVersionOne)) ||
            rawSize > 128 * 1024 * 1024) {
            return false;
        }

        std::vector<uint8_t> data(static_cast<size_t>(rawSize));
        in.seekg(0, std::ios::beg);
        if (!in.read(reinterpret_cast<char *>(data.data()), rawSize)) {
            return false;
        }

        VkPipelineCacheHeaderVersionOne hdr = {};
        std::memcpy(&hdr, data.data(), sizeof(hdr));
        if (hdr.headerSize < sizeof(VkPipelineCacheHeaderVersionOne) ||
            hdr.headerVersion != VK_PIPELINE_CACHE_HEADER_VERSION_ONE ||
            hdr.vendorID != physicalDeviceProperties.vendorID ||
            hdr.deviceID != physicalDeviceProperties.deviceID ||
            std::memcmp(hdr.pipelineCacheUUID, physicalDeviceProperties.pipelineCacheUUID, VK_UUID_SIZE) != 0) {
            return false;
        }

        VkPipelineCacheCreateInfo cacheInfo = {};
        cacheInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
        cacheInfo.initialDataSize = data.size();
        cacheInfo.pInitialData = data.data();

        VkPipelineCache loaded = VK_NULL_HANDLE;
        if (vkCreatePipelineCache(vk, &cacheInfo, nullptr, &loaded) != VK_SUCCESS || loaded == VK_NULL_HANDLE) {
            return false;
        }

        if (pipelineCache != VK_NULL_HANDLE) {
            vkMergePipelineCaches(vk, loaded, 1, &pipelineCache);
            vkDestroyPipelineCache(vk, pipelineCache, nullptr);
        }
        pipelineCache = loaded;
        pipelineCacheLastSavedCreations = pipelineCacheCreations.load(std::memory_order_relaxed);
        return true;
    }

    bool VulkanDevice::savePipelineCache(const std::string &path, bool onlyIfModified) {
        std::lock_guard<std::mutex> lock(pipelineCacheMutex);
        if (vk == VK_NULL_HANDLE || pipelineCache == VK_NULL_HANDLE || path.empty()) {
            return false;
        }

        const uint32_t currentCreations = pipelineCacheCreations.load(std::memory_order_relaxed);
        if (onlyIfModified && currentCreations == pipelineCacheLastSavedCreations) {
            return false;
        }

        size_t dataSize = 0;
        if (vkGetPipelineCacheData(vk, pipelineCache, &dataSize, nullptr) != VK_SUCCESS ||
            dataSize <= sizeof(VkPipelineCacheHeaderVersionOne)) {
            return false;
        }

        std::vector<uint8_t> data(dataSize);
        if (vkGetPipelineCacheData(vk, pipelineCache, &dataSize, data.data()) != VK_SUCCESS ||
            dataSize <= sizeof(VkPipelineCacheHeaderVersionOne)) {
            return false;
        }
        data.resize(dataSize);

        std::error_code ec;
        const std::filesystem::path targetPath(path);
        if (!targetPath.parent_path().empty()) {
            std::filesystem::create_directories(targetPath.parent_path(), ec);
        }
        const std::filesystem::path tmpPath = targetPath.string() + ".tmp";
        {
            std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
            if (!out) {
                return false;
            }
            out.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
            out.flush();
            if (!out.good()) {
                std::filesystem::remove(tmpPath, ec);
                return false;
            }
        }
        std::filesystem::rename(tmpPath, targetPath, ec);
        if (ec) {
            std::filesystem::remove(tmpPath, ec);
            return false;
        }

        pipelineCacheLastSavedCreations = currentCreations;
        return true;
    }

    // VulkanInterface

#if defined(__ANDROID__)
    namespace {
        std::string g_androidTmpLibDir;
        std::string g_androidHookLibDir;
        std::string g_androidCustomDriverDir;
        std::string g_androidCustomDriverName;
        bool g_androidCustomDriverActive = false;
    }

    void setAndroidCustomDriverConfig(const std::string &tmpLibDir, const std::string &hookLibDir,
                                      const std::string &customDriverDir, const std::string &customDriverName) {
        g_androidTmpLibDir = tmpLibDir;
        g_androidHookLibDir = hookLibDir;
        g_androidCustomDriverDir = customDriverDir;
        g_androidCustomDriverName = customDriverName;
        g_androidCustomDriverActive = false;
    }

    bool isAndroidCustomDriverActive() { return g_androidCustomDriverActive; }
#endif

    VulkanInterface::VulkanInterface() {
#   if defined(__PROSPERO__)
        // No Vulkan loader on the console: the RADV linked into the title is
        // the driver, and its ICD entry point gives every command
        volkInitializeCustom(vk_icdGetInstanceProcAddr);
        VkResult res = (vkCreateInstance != nullptr) ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED;
#   else
#       if defined(__ANDROID__)
        bool custom_vulkan = false;
        if (!g_androidCustomDriverDir.empty() && !g_androidCustomDriverName.empty()) {
            std::string driver_dir = g_androidCustomDriverDir;
            if (driver_dir.back() != '/')
                driver_dir.push_back('/');
#           if defined(WOS_HAVE_ADRENOTOOLS)
            dlerror();
            void *vk_loader = adrenotools_open_libvulkan(
                RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM,
                g_androidTmpLibDir.empty() ? nullptr : g_androidTmpLibDir.c_str(),
                g_androidHookLibDir.c_str(), driver_dir.c_str(),
                g_androidCustomDriverName.c_str(), nullptr, nullptr);
            if (vk_loader) {
                dlerror();
                auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
                    dlsym(vk_loader, "vkGetInstanceProcAddr"));
                const char *sym_err = gipa ? nullptr : dlerror();
                if (gipa) {
                    volkInitializeCustom(gipa);
                    custom_vulkan = true;
                    g_androidCustomDriverActive = true;
                    fprintf(stderr,
                            "[gpu] AdrenoTools custom Vulkan driver ready: name=%s dir=%s hooks=%s tmp=%s\n",
                            g_androidCustomDriverName.c_str(), driver_dir.c_str(),
                            g_androidHookLibDir.c_str(), g_androidTmpLibDir.c_str());
                } else {
                    fprintf(stderr,
                            "[gpu] AdrenoTools custom Vulkan driver '%s': dlsym(vkGetInstanceProcAddr) failed: %s; falling back to system driver\n",
                            g_androidCustomDriverName.c_str(), sym_err ? sym_err : "unknown error");
                }
            } else {
                const char *err = dlerror();
                fprintf(stderr,
                        "[gpu] AdrenoTools custom Vulkan driver '%s' failed to load (dir=%s hooks=%s tmp=%s): %s; falling back to system driver\n",
                        g_androidCustomDriverName.c_str(), driver_dir.c_str(),
                        g_androidHookLibDir.c_str(), g_androidTmpLibDir.c_str(),
                        err ? err : "unknown error");
            }
#           else
            fprintf(stderr,
                    "[gpu] AdrenoTools custom Vulkan driver '%s' requested but WOS_HAVE_ADRENOTOOLS is not compiled in; falling back to system driver\n",
                    g_androidCustomDriverName.c_str());
#           endif
        }
        VkResult res = custom_vulkan ? VK_SUCCESS : volkInitialize();
#       else
        VkResult res = volkInitialize();
#       endif
#   endif
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("volkInitialize failed with error code 0x%X.", res);
            return;
        }

        uint32_t desiredApiVersion = VK_API_VERSION_1_2;
        if (vkEnumerateInstanceVersion != nullptr) {
            uint32_t instanceVersion = VK_API_VERSION_1_0;
            if (vkEnumerateInstanceVersion(&instanceVersion) == VK_SUCCESS) {
                desiredApiVersion = std::min(instanceVersion, VK_API_VERSION_1_3);
            }
        }
        appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        appInfo.pApplicationName = "plume";
        appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
        appInfo.pEngineName = "plume";
        appInfo.engineVersion = VK_MAKE_VERSION(1, 0, 0);
        appInfo.apiVersion = desiredApiVersion;

        VkInstanceCreateInfo createInfo = {};
        createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        createInfo.pApplicationInfo = &appInfo;
        createInfo.ppEnabledLayerNames = nullptr;
        createInfo.enabledLayerCount = 0;

#   ifdef __APPLE__
        createInfo.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
#   endif

        // Check for extensions.
        uint32_t extensionCount;
        vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, nullptr);

        std::vector<VkExtensionProperties> availableExtensions(extensionCount);
        vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, availableExtensions.data());

        std::unordered_set<std::string> requiredExtensions = RequiredInstanceExtensions;
        std::unordered_set<std::string> supportedOptionalExtensions;
#   if DLSS_ENABLED
        const std::unordered_set<std::string> dlssExtensions = DLSS::getRequiredInstanceExtensionsVulkan();
#   endif

#   if PLUME_SDL_VULKAN_ENABLED
        // Which surface extension this yields depends on the video driver SDL
        // picked, so the platform choice happens here rather than at compile time.
        // SDL reads its video device unguarded, so it has to be up first.
        if (SDL_WasInit(SDL_INIT_VIDEO)) {
            uint32_t sdlVulkanExtensionCount = 0;
            char const *const *sdlVulkanExtensions = SDL_Vulkan_GetInstanceExtensions(&sdlVulkanExtensionCount);
            if (sdlVulkanExtensions != nullptr) {
                for (uint32_t i = 0; i < sdlVulkanExtensionCount; i++) {
                    requiredExtensions.insert(sdlVulkanExtensions[i]);
                }
            }
            else {
                logVulkanDiagnostic("SDL_Vulkan_GetInstanceExtensions failed with error %s.", SDL_GetError());
            }
        }
#   endif

        std::unordered_set<std::string> missingRequiredExtensions = requiredExtensions;
        for (uint32_t i = 0; i < extensionCount; i++) {
            const std::string extensionName(availableExtensions[i].extensionName);
            missingRequiredExtensions.erase(extensionName);

            if (OptionalInstanceExtensions.find(extensionName) != OptionalInstanceExtensions.end()) {
                supportedOptionalExtensions.insert(extensionName);
            }
#       if DLSS_ENABLED
            else if (dlssExtensions.find(extensionName) != dlssExtensions.end()) {
                supportedOptionalExtensions.insert(extensionName);
            }
#       endif
        }

        if (!missingRequiredExtensions.empty()) {
            for (const std::string &extension : missingRequiredExtensions) {
                logVulkanDiagnostic("Missing required extension: %s.", extension.c_str());
            }

            logVulkanDiagnostic("Unable to create instance. Required extensions are missing.");
            return;
        }

        std::vector<const char *> enabledExtensions;
        for (const std::string &extension : requiredExtensions) {
            enabledExtensions.push_back(extension.c_str());
        }

        for (const std::string &extension : supportedOptionalExtensions) {
            enabledExtensions.push_back(extension.c_str());
        }

        createInfo.ppEnabledExtensionNames = enabledExtensions.data();
        createInfo.enabledExtensionCount = uint32_t(enabledExtensions.size());

#   ifdef VULKAN_VALIDATION_LAYER_ENABLED
        // Search for validation layer and enabled it.
        uint32_t layerCount;
        vkEnumerateInstanceLayerProperties(&layerCount, nullptr);

        std::vector<VkLayerProperties> availableLayers(layerCount);
        vkEnumerateInstanceLayerProperties(&layerCount, availableLayers.data());
        
        const char validationLayerName[] = "VK_LAYER_KHRONOS_validation";
        const char *enabledLayerNames[] = { validationLayerName };
        for (const VkLayerProperties &layerProperties : availableLayers) {
            if (strcmp(layerProperties.layerName, validationLayerName) == 0) {
                createInfo.ppEnabledLayerNames = enabledLayerNames;
                createInfo.enabledLayerCount = 1;
                break;
            }
        }
#   endif
        
        res = vkCreateInstance(&createInfo, nullptr, &instance);
        if (res != VK_SUCCESS) {
            logVulkanDiagnostic("vkCreateInstance failed with error code 0x%X.", res);
            return;
        }

        volkLoadInstance(instance);

        // Fill capabilities.
        capabilities.shaderFormat = RenderShaderFormat::SPIRV;

        // Fill device names.
        uint32_t deviceCount = 0;
        vkEnumeratePhysicalDevices(instance, &deviceCount, nullptr);
        if (deviceCount > 0) {
            std::vector<VkPhysicalDevice> physicalDevices(deviceCount);
            vkEnumeratePhysicalDevices(instance, &deviceCount, physicalDevices.data());

            for (uint32_t i = 0; i < deviceCount; i++) {
                VkPhysicalDeviceProperties deviceProperties;
                vkGetPhysicalDeviceProperties(physicalDevices[i], &deviceProperties);
                uint32_t deviceTypeIndex = deviceProperties.deviceType;
                if (deviceTypeIndex <= 4) {
                    deviceNames.emplace_back(deviceProperties.deviceName);
                }
            }
        }
    }

    VulkanInterface::~VulkanInterface() {
        if (instance != nullptr) {
            vkDestroyInstance(instance, nullptr);
        }
    }

    std::unique_ptr<RenderDevice> VulkanInterface::createDevice(const std::string &preferredDeviceName) {
        std::unique_ptr<VulkanDevice> createdDevice = std::make_unique<VulkanDevice>(this, preferredDeviceName);
        return createdDevice->isValid() ? std::move(createdDevice) : nullptr;
    }

    const RenderInterfaceCapabilities &VulkanInterface::getCapabilities() const {
        return capabilities;
    }

    const std::vector<std::string> &VulkanInterface::getDeviceNames() const {
        return deviceNames;
    }

    bool VulkanInterface::isValid() const {
        return instance != nullptr;
    }

    // Global creation function.

    std::unique_ptr<RenderInterface> CreateVulkanInterface() {
        std::unique_ptr<VulkanInterface> createdInterface = std::make_unique<VulkanInterface>();
        return createdInterface->isValid() ? std::move(createdInterface) : nullptr;
    }
};
