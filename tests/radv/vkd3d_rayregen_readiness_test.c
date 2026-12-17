/* SPDX-License-Identifier: MIT
 *
 * Vulkan 1.4 Ray-Regeneration / CoopMat2 readiness probe for vkd3d-proton on macOS RADV.
 *
 * Creates a Vulkan 1.4 instance with pEngineName = "vkd3d" (matching RADV's
 * vkd3d driconf profile) and verifies enumeration + feature bits for:
 *   - VK_EXT_metal_surface (instance extension)
 *   - VK_NV_cooperative_matrix2 (device extension + features)
 *   - VK_EXT_shader_float8 (device extension + features)
 *   - VK_AMD_device_coherent_memory (device extension + features)
 *   - VK_KHR_ray_query (device extension + features)
 *
 * Also probes optional RDNA 4 Ray-Regeneration companion extensions:
 *   - VK_KHR_shader_bfloat16 (shaderBFloat16DotProduct)
 *   - VK_EXT_cooperative_matrix_maintenance1
 *   - VK_EXT_shader_replicated_composites
 *   - VK_KHR_ray_tracing_maintenance1
 *
 * Build & run offline self-test (Linux/macOS, ASan+UBSan, no GPU required):
 *   cc -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
 *      -fno-sanitize-recover=all tests/radv/vkd3d_rayregen_readiness_test.c \
 *      -ldl -o vkd3d_rayregen_readiness_test
 *   ./vkd3d_rayregen_readiness_test --offline-selftest
 *
 * Run live against macOS RADV ICD or Vulkan loader:
 *   ./vkd3d_rayregen_readiness_test [--icd /path/to/libvulkan_radeon.dylib] [--device-index N]
 */

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include <assert.h>
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Portability guards for older Vulkan-Headers installations. */
#ifndef VK_API_VERSION_1_4
#define VK_API_VERSION_1_4 VK_MAKE_API_VERSION(0, 1, 4, 0)
#endif

#ifndef VK_KHR_SURFACE_EXTENSION_NAME
#define VK_KHR_SURFACE_EXTENSION_NAME "VK_KHR_surface"
#endif

#ifndef VK_EXT_METAL_SURFACE_EXTENSION_NAME
#define VK_EXT_METAL_SURFACE_EXTENSION_NAME "VK_EXT_metal_surface"
#endif

#ifndef VK_NV_COOPERATIVE_MATRIX_2_EXTENSION_NAME
#define VK_NV_COOPERATIVE_MATRIX_2_EXTENSION_NAME "VK_NV_cooperative_matrix2"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_2_FEATURES_NV ((VkStructureType)1000593000)
typedef struct VkPhysicalDeviceCooperativeMatrix2FeaturesNV {
    VkStructureType sType;
    void *pNext;
    VkBool32 cooperativeMatrixWorkgroupScope;
    VkBool32 cooperativeMatrixFlexibleDimensions;
    VkBool32 cooperativeMatrixReductions;
    VkBool32 cooperativeMatrixConversions;
    VkBool32 cooperativeMatrixPerElementOperations;
    VkBool32 cooperativeMatrixTensorAddressing;
    VkBool32 cooperativeMatrixBlockLoads;
} VkPhysicalDeviceCooperativeMatrix2FeaturesNV;
#endif

#ifndef VK_EXT_SHADER_FLOAT8_EXTENSION_NAME
#define VK_EXT_SHADER_FLOAT8_EXTENSION_NAME "VK_EXT_shader_float8"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT ((VkStructureType)1000567000)
typedef struct VkPhysicalDeviceShaderFloat8FeaturesEXT {
    VkStructureType sType;
    void *pNext;
    VkBool32 shaderFloat8;
    VkBool32 shaderFloat8CooperativeMatrix;
} VkPhysicalDeviceShaderFloat8FeaturesEXT;
#endif

#ifndef VK_AMD_DEVICE_COHERENT_MEMORY_EXTENSION_NAME
#define VK_AMD_DEVICE_COHERENT_MEMORY_EXTENSION_NAME "VK_AMD_device_coherent_memory"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COHERENT_MEMORY_FEATURES_AMD ((VkStructureType)1000229000)
typedef struct VkPhysicalDeviceCoherentMemoryFeaturesAMD {
    VkStructureType sType;
    void *pNext;
    VkBool32 deviceCoherentMemory;
} VkPhysicalDeviceCoherentMemoryFeaturesAMD;
#endif

#ifndef VK_KHR_RAY_QUERY_EXTENSION_NAME
#define VK_KHR_RAY_QUERY_EXTENSION_NAME "VK_KHR_ray_query"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR ((VkStructureType)1000348013)
typedef struct VkPhysicalDeviceRayQueryFeaturesKHR {
    VkStructureType sType;
    void *pNext;
    VkBool32 rayQuery;
} VkPhysicalDeviceRayQueryFeaturesKHR;
#endif

#ifndef VK_KHR_SHADER_BFLOAT16_EXTENSION_NAME
#define VK_KHR_SHADER_BFLOAT16_EXTENSION_NAME "VK_KHR_shader_bfloat16"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_BFLOAT16_FEATURES_KHR ((VkStructureType)1000141000)
typedef struct VkPhysicalDeviceShaderBfloat16FeaturesKHR {
    VkStructureType sType;
    void *pNext;
    VkBool32 shaderBFloat16Type;
    VkBool32 shaderBFloat16DotProduct;
    VkBool32 shaderBFloat16CooperativeMatrix;
} VkPhysicalDeviceShaderBfloat16FeaturesKHR;
#endif

#ifndef VK_EXT_COOPERATIVE_MATRIX_MAINTENANCE_1_EXTENSION_NAME
#define VK_EXT_COOPERATIVE_MATRIX_MAINTENANCE_1_EXTENSION_NAME "VK_EXT_cooperative_matrix_maintenance1"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_MAINTENANCE_1_FEATURES_EXT ((VkStructureType)1000659000)
typedef struct VkPhysicalDeviceCooperativeMatrixMaintenance1FeaturesEXT {
    VkStructureType sType;
    void *pNext;
    VkBool32 cooperativeMatrixProperties2;
    VkBool32 cooperativeMatrixReductions;
    VkBool32 cooperativeMatrixConversions;
    VkBool32 cooperativeMatrixPerElementOperations;
    VkBool32 cooperativeMatrixGetCoordinate;
} VkPhysicalDeviceCooperativeMatrixMaintenance1FeaturesEXT;
#endif

#ifndef VK_EXT_SHADER_REPLICATED_COMPOSITES_EXTENSION_NAME
#define VK_EXT_SHADER_REPLICATED_COMPOSITES_EXTENSION_NAME "VK_EXT_shader_replicated_composites"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_REPLICATED_COMPOSITES_FEATURES_EXT ((VkStructureType)1000564000)
typedef struct VkPhysicalDeviceShaderReplicatedCompositesFeaturesEXT {
    VkStructureType sType;
    void *pNext;
    VkBool32 shaderReplicatedComposites;
} VkPhysicalDeviceShaderReplicatedCompositesFeaturesEXT;
#endif

#ifndef VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME
#define VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME "VK_KHR_ray_tracing_maintenance1"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_MAINTENANCE_1_FEATURES_KHR ((VkStructureType)1000386000)
typedef struct VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR {
    VkStructureType sType;
    void *pNext;
    VkBool32 rayTracingMaintenance1;
    VkBool32 rayTracingPipelineTraceRaysIndirect2;
} VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR;
#endif

typedef struct {
    VkResult result;
    uint32_t vendor_id;
    uint32_t device_id;
    uint32_t api_version;
    char device_name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];

    /* Mandatory vkd3d Ray-Regeneration / CoopMat2 readiness gates */
    bool has_api_1_4;
    bool has_khr_surface;
    bool has_metal_surface;
    bool has_coop_matrix2_ext;
    bool has_coop_matrix2_feat;
    bool has_shader_float8_ext;
    bool has_shader_float8_feat;
    bool has_amd_coherent_mem_ext;
    bool has_amd_coherent_mem_feat;
    bool has_ray_query_ext;
    bool has_ray_query_feat;

    /* Optional companion RDNA 4 Ray-Regeneration / ML extensions */
    bool has_bf16_dot_product;
    bool has_coop_matrix_maint1;
    bool has_replicated_composites;
    bool has_rt_maint1;

    bool ready;
} vkd3d_readiness_report_t;

static bool has_ext(const VkExtensionProperties *exts, uint32_t count, const char *name) {
    for (uint32_t i = 0u; i < count; ++i) {
        if (strcmp(exts[i].extensionName, name) == 0) return true;
    }
    return false;
}

static VkResult vkd3d_run_readiness_probe(PFN_vkGetInstanceProcAddr gipa,
                                          int32_t requested_device_index,
                                          vkd3d_readiness_report_t *out) {
    if (!gipa || !out) return VK_ERROR_INITIALIZATION_FAILED;
    memset(out, 0, sizeof(*out));

    PFN_vkEnumerateInstanceExtensionProperties enum_inst_exts =
        (PFN_vkEnumerateInstanceExtensionProperties)gipa(VK_NULL_HANDLE,
                                                         "vkEnumerateInstanceExtensionProperties");
    PFN_vkCreateInstance create_instance =
        (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (!enum_inst_exts || !create_instance) {
        out->result = VK_ERROR_INITIALIZATION_FAILED;
        return out->result;
    }

    uint32_t inst_ext_count = 0u;
    VkResult r = enum_inst_exts(NULL, &inst_ext_count, NULL);
    if (r != VK_SUCCESS) {
        out->result = r;
        return r;
    }
    VkExtensionProperties *inst_exts = NULL;
    if (inst_ext_count > 0u) {
        inst_exts = (VkExtensionProperties *)calloc(inst_ext_count, sizeof(*inst_exts));
        if (!inst_exts) {
            out->result = VK_ERROR_OUT_OF_HOST_MEMORY;
            return out->result;
        }
        r = enum_inst_exts(NULL, &inst_ext_count, inst_exts);
        if (r != VK_SUCCESS) {
            free(inst_exts);
            out->result = r;
            return r;
        }
    }

    out->has_khr_surface = inst_exts && has_ext(inst_exts, inst_ext_count, VK_KHR_SURFACE_EXTENSION_NAME);
    out->has_metal_surface = inst_exts && has_ext(inst_exts, inst_ext_count, VK_EXT_METAL_SURFACE_EXTENSION_NAME);
    free(inst_exts);

    const char *en_inst_exts[2];
    uint32_t n_en_inst_exts = 0u;
    if (out->has_khr_surface) en_inst_exts[n_en_inst_exts++] = VK_KHR_SURFACE_EXTENSION_NAME;
    if (out->has_metal_surface) en_inst_exts[n_en_inst_exts++] = VK_EXT_METAL_SURFACE_EXTENSION_NAME;

    const VkApplicationInfo app_info = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "garnet-vkd3d-rayregen-readiness",
        .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
        .pEngineName = "vkd3d",
        .engineVersion = VK_MAKE_VERSION(3, 0, 1),
        .apiVersion = VK_API_VERSION_1_4,
    };
    const VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app_info,
        .enabledExtensionCount = n_en_inst_exts,
        .ppEnabledExtensionNames = n_en_inst_exts ? en_inst_exts : NULL,
    };

    VkInstance inst = VK_NULL_HANDLE;
    r = create_instance(&ici, NULL, &inst);
    if (r != VK_SUCCESS || inst == VK_NULL_HANDLE) {
        out->result = (r != VK_SUCCESS) ? r : VK_ERROR_INITIALIZATION_FAILED;
        return out->result;
    }

    PFN_vkDestroyInstance destroy_instance =
        (PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance");
    PFN_vkEnumeratePhysicalDevices enum_pds =
        (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties get_pd_props =
        (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties");
    PFN_vkEnumerateDeviceExtensionProperties enum_dev_exts =
        (PFN_vkEnumerateDeviceExtensionProperties)gipa(inst, "vkEnumerateDeviceExtensionProperties");
    PFN_vkGetPhysicalDeviceFeatures2 get_pd_feats2 =
        (PFN_vkGetPhysicalDeviceFeatures2)gipa(inst, "vkGetPhysicalDeviceFeatures2");

    if (!destroy_instance || !enum_pds || !get_pd_props || !enum_dev_exts || !get_pd_feats2) {
        if (destroy_instance) destroy_instance(inst, NULL);
        out->result = VK_ERROR_INITIALIZATION_FAILED;
        return out->result;
    }

    uint32_t pd_count = 0u;
    r = enum_pds(inst, &pd_count, NULL);
    if (r != VK_SUCCESS || pd_count == 0u) {
        destroy_instance(inst, NULL);
        out->result = (r != VK_SUCCESS) ? r : VK_ERROR_INITIALIZATION_FAILED;
        return out->result;
    }

    VkPhysicalDevice *pds = (VkPhysicalDevice *)calloc(pd_count, sizeof(*pds));
    if (!pds) {
        destroy_instance(inst, NULL);
        out->result = VK_ERROR_OUT_OF_HOST_MEMORY;
        return out->result;
    }
    r = enum_pds(inst, &pd_count, pds);
    if (r != VK_SUCCESS || pd_count == 0u) {
        free(pds);
        destroy_instance(inst, NULL);
        out->result = (r != VK_SUCCESS) ? r : VK_ERROR_INITIALIZATION_FAILED;
        return out->result;
    }

    uint32_t chosen = 0u;
    VkPhysicalDeviceProperties chosen_props;
    memset(&chosen_props, 0, sizeof(chosen_props));
    if (requested_device_index >= 0) {
        if ((uint32_t)requested_device_index >= pd_count) {
            free(pds);
            destroy_instance(inst, NULL);
            out->result = VK_ERROR_INITIALIZATION_FAILED;
            return out->result;
        }
        chosen = (uint32_t)requested_device_index;
        get_pd_props(pds[chosen], &chosen_props);
    } else {
        get_pd_props(pds[0], &chosen_props);
        for (uint32_t i = 0u; i < pd_count; ++i) {
            VkPhysicalDeviceProperties p;
            memset(&p, 0, sizeof(p));
            get_pd_props(pds[i], &p);
            if (p.vendorID == 0x1002u) {
                chosen = i;
                chosen_props = p;
                break;
            }
        }
    }

    VkPhysicalDevice pd = pds[chosen];
    free(pds);

    out->vendor_id = chosen_props.vendorID;
    out->device_id = chosen_props.deviceID;
    out->api_version = chosen_props.apiVersion;
    snprintf(out->device_name, sizeof(out->device_name), "%s", chosen_props.deviceName);
    out->has_api_1_4 = (chosen_props.apiVersion >= VK_API_VERSION_1_4);

    uint32_t dev_ext_count = 0u;
    r = enum_dev_exts(pd, NULL, &dev_ext_count, NULL);
    if (r != VK_SUCCESS) {
        destroy_instance(inst, NULL);
        out->result = r;
        return r;
    }
    VkExtensionProperties *dev_exts = NULL;
    if (dev_ext_count > 0u) {
        dev_exts = (VkExtensionProperties *)calloc(dev_ext_count, sizeof(*dev_exts));
        if (!dev_exts) {
            destroy_instance(inst, NULL);
            out->result = VK_ERROR_OUT_OF_HOST_MEMORY;
            return out->result;
        }
        r = enum_dev_exts(pd, NULL, &dev_ext_count, dev_exts);
        if (r != VK_SUCCESS) {
            free(dev_exts);
            destroy_instance(inst, NULL);
            out->result = r;
            return r;
        }
    }

    out->has_coop_matrix2_ext =
        dev_exts && has_ext(dev_exts, dev_ext_count, VK_NV_COOPERATIVE_MATRIX_2_EXTENSION_NAME);
    out->has_shader_float8_ext =
        dev_exts && has_ext(dev_exts, dev_ext_count, VK_EXT_SHADER_FLOAT8_EXTENSION_NAME);
    out->has_amd_coherent_mem_ext =
        dev_exts && has_ext(dev_exts, dev_ext_count, VK_AMD_DEVICE_COHERENT_MEMORY_EXTENSION_NAME);
    out->has_ray_query_ext =
        dev_exts && has_ext(dev_exts, dev_ext_count, VK_KHR_RAY_QUERY_EXTENSION_NAME);

    const bool has_bf16_ext =
        dev_exts && has_ext(dev_exts, dev_ext_count, VK_KHR_SHADER_BFLOAT16_EXTENSION_NAME);
    const bool has_cm_maint1_ext =
        dev_exts && has_ext(dev_exts, dev_ext_count, VK_EXT_COOPERATIVE_MATRIX_MAINTENANCE_1_EXTENSION_NAME);
    const bool has_rep_comp_ext =
        dev_exts && has_ext(dev_exts, dev_ext_count, VK_EXT_SHADER_REPLICATED_COMPOSITES_EXTENSION_NAME);
    const bool has_rt_maint1_ext =
        dev_exts && has_ext(dev_exts, dev_ext_count, VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME);
    free(dev_exts);

    VkPhysicalDeviceFeatures2 f2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
    };
    VkPhysicalDeviceCooperativeMatrix2FeaturesNV cm2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_2_FEATURES_NV,
    };
    VkPhysicalDeviceShaderFloat8FeaturesEXT fp8 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT,
    };
    VkPhysicalDeviceCoherentMemoryFeaturesAMD coherent = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COHERENT_MEMORY_FEATURES_AMD,
    };
    VkPhysicalDeviceRayQueryFeaturesKHR rq = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR,
    };
    VkPhysicalDeviceShaderBfloat16FeaturesKHR bf16 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_BFLOAT16_FEATURES_KHR,
    };
    VkPhysicalDeviceCooperativeMatrixMaintenance1FeaturesEXT cm_maint1 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_MAINTENANCE_1_FEATURES_EXT,
    };
    VkPhysicalDeviceShaderReplicatedCompositesFeaturesEXT rep_comp = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_REPLICATED_COMPOSITES_FEATURES_EXT,
    };
    VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR rt_maint1 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_MAINTENANCE_1_FEATURES_KHR,
    };

    void **tail = &f2.pNext;
    #define CHAIN_IF(COND, STRUCT) do { \
        if (COND) { \
            *tail = &(STRUCT); \
            tail = &(STRUCT).pNext; \
        } \
    } while (0)
    CHAIN_IF(out->has_coop_matrix2_ext, cm2);
    CHAIN_IF(out->has_shader_float8_ext, fp8);
    CHAIN_IF(out->has_amd_coherent_mem_ext, coherent);
    CHAIN_IF(out->has_ray_query_ext, rq);
    CHAIN_IF(has_bf16_ext, bf16);
    CHAIN_IF(has_cm_maint1_ext, cm_maint1);
    CHAIN_IF(has_rep_comp_ext, rep_comp);
    CHAIN_IF(has_rt_maint1_ext, rt_maint1);
    #undef CHAIN_IF

    get_pd_feats2(pd, &f2);

    out->has_coop_matrix2_feat = out->has_coop_matrix2_ext && (
        cm2.cooperativeMatrixWorkgroupScope != VK_FALSE ||
        cm2.cooperativeMatrixFlexibleDimensions != VK_FALSE ||
        cm2.cooperativeMatrixReductions != VK_FALSE ||
        cm2.cooperativeMatrixConversions != VK_FALSE ||
        cm2.cooperativeMatrixPerElementOperations != VK_FALSE ||
        cm2.cooperativeMatrixTensorAddressing != VK_FALSE ||
        cm2.cooperativeMatrixBlockLoads != VK_FALSE);
    out->has_shader_float8_feat = out->has_shader_float8_ext && (
        fp8.shaderFloat8 != VK_FALSE ||
        fp8.shaderFloat8CooperativeMatrix != VK_FALSE);
    out->has_amd_coherent_mem_feat =
        out->has_amd_coherent_mem_ext && coherent.deviceCoherentMemory != VK_FALSE;
    out->has_ray_query_feat =
        out->has_ray_query_ext && rq.rayQuery != VK_FALSE;

    out->has_bf16_dot_product = has_bf16_ext && bf16.shaderBFloat16DotProduct != VK_FALSE;
    out->has_coop_matrix_maint1 = has_cm_maint1_ext && (
        cm_maint1.cooperativeMatrixProperties2 != VK_FALSE ||
        cm_maint1.cooperativeMatrixReductions != VK_FALSE ||
        cm_maint1.cooperativeMatrixConversions != VK_FALSE ||
        cm_maint1.cooperativeMatrixPerElementOperations != VK_FALSE ||
        cm_maint1.cooperativeMatrixGetCoordinate != VK_FALSE);
    out->has_replicated_composites =
        has_rep_comp_ext && rep_comp.shaderReplicatedComposites != VK_FALSE;
    out->has_rt_maint1 =
        has_rt_maint1_ext && rt_maint1.rayTracingMaintenance1 != VK_FALSE;

    out->ready =
        out->has_api_1_4 &&
        out->has_metal_surface &&
        out->has_coop_matrix2_ext && out->has_coop_matrix2_feat &&
        out->has_shader_float8_ext && out->has_shader_float8_feat &&
        out->has_amd_coherent_mem_ext && out->has_amd_coherent_mem_feat &&
        out->has_ray_query_ext && out->has_ray_query_feat;

    destroy_instance(inst, NULL);
    out->result = VK_SUCCESS;
    return VK_SUCCESS;
}

static void print_report(const vkd3d_readiness_report_t *rep) {
    printf("device: %s (vendor=0x%04x device=0x%04x api=%u.%u.%u)\n",
           rep->device_name, rep->vendor_id, rep->device_id,
           VK_API_VERSION_MAJOR(rep->api_version),
           VK_API_VERSION_MINOR(rep->api_version),
           VK_API_VERSION_PATCH(rep->api_version));
    printf("  [req] Vulkan >= 1.4                     : %s\n", rep->has_api_1_4 ? "PASS" : "FAIL");
    printf("  [req] VK_EXT_metal_surface              : %s\n", rep->has_metal_surface ? "PASS" : "FAIL");
    printf("  [req] VK_NV_cooperative_matrix2         : ext=%d feat=%d (%s)\n",
           rep->has_coop_matrix2_ext ? 1 : 0, rep->has_coop_matrix2_feat ? 1 : 0,
           (rep->has_coop_matrix2_ext && rep->has_coop_matrix2_feat) ? "PASS" : "FAIL");
    printf("  [req] VK_EXT_shader_float8              : ext=%d feat=%d (%s)\n",
           rep->has_shader_float8_ext ? 1 : 0, rep->has_shader_float8_feat ? 1 : 0,
           (rep->has_shader_float8_ext && rep->has_shader_float8_feat) ? "PASS" : "FAIL");
    printf("  [req] VK_AMD_device_coherent_memory     : ext=%d feat=%d (%s)\n",
           rep->has_amd_coherent_mem_ext ? 1 : 0, rep->has_amd_coherent_mem_feat ? 1 : 0,
           (rep->has_amd_coherent_mem_ext && rep->has_amd_coherent_mem_feat) ? "PASS" : "FAIL");
    printf("  [req] VK_KHR_ray_query                  : ext=%d feat=%d (%s)\n",
           rep->has_ray_query_ext ? 1 : 0, rep->has_ray_query_feat ? 1 : 0,
           (rep->has_ray_query_ext && rep->has_ray_query_feat) ? "PASS" : "FAIL");
    printf("  [opt] shaderBFloat16DotProduct          : %s\n", rep->has_bf16_dot_product ? "ON" : "OFF");
    printf("  [opt] VK_EXT_cooperative_matrix_maint1  : %s\n", rep->has_coop_matrix_maint1 ? "ON" : "OFF");
    printf("  [opt] VK_EXT_shader_replicated_comp     : %s\n", rep->has_replicated_composites ? "ON" : "OFF");
    printf("  [opt] VK_KHR_ray_tracing_maintenance1   : %s\n", rep->has_rt_maint1 ? "ON" : "OFF");
    printf("vkd3d ray-regeneration / coopmat2 readiness: %s\n", rep->ready ? "PASS" : "FAIL");
}

/* ---- Deterministic Offline Self-Test (Mock RADV Vulkan 1.4 ICD) ---- */

typedef struct {
    uint32_t api_version;
    bool omit_metal_surface;
    bool omit_coop_matrix2;
    bool disable_coop_matrix2_feat;
    bool omit_shader_float8;
    bool disable_shader_float8_feat;
    bool omit_amd_coherent_mem;
    bool disable_amd_coherent_mem_feat;
    bool omit_ray_query;
    bool disable_ray_query_feat;

    char last_engine_name[64];
    uint32_t last_app_api_version;
    bool saw_metal_surface_enabled;
    uint32_t instances_created;
    uint32_t instances_destroyed;
} mock_icd_state_t;

static mock_icd_state_t g_mock_icd;

static VKAPI_ATTR VkResult VKAPI_CALL mock_enum_inst_exts(const char *layer,
                                                          uint32_t *count,
                                                          VkExtensionProperties *out) {
    (void)layer;
    const char *exts[2];
    uint32_t total = 0u;
    exts[total++] = VK_KHR_SURFACE_EXTENSION_NAME;
    if (!g_mock_icd.omit_metal_surface) {
        exts[total++] = VK_EXT_METAL_SURFACE_EXTENSION_NAME;
    }
    if (!out) {
        *count = total;
        return VK_SUCCESS;
    }
    uint32_t n = (*count < total) ? *count : total;
    for (uint32_t i = 0u; i < n; ++i) {
        memset(&out[i], 0, sizeof(out[i]));
        snprintf(out[i].extensionName, sizeof(out[i].extensionName), "%s", exts[i]);
        out[i].specVersion = 1u;
    }
    *count = n;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_create_inst(const VkInstanceCreateInfo *ci,
                                                       const VkAllocationCallbacks *ac,
                                                       VkInstance *out) {
    (void)ac;
    g_mock_icd.last_engine_name[0] = '\0';
    g_mock_icd.last_app_api_version = 0u;
    g_mock_icd.saw_metal_surface_enabled = false;
    if (ci && ci->pApplicationInfo) {
        g_mock_icd.last_app_api_version = ci->pApplicationInfo->apiVersion;
        if (ci->pApplicationInfo->pEngineName) {
            snprintf(g_mock_icd.last_engine_name, sizeof(g_mock_icd.last_engine_name),
                     "%s", ci->pApplicationInfo->pEngineName);
        }
    }
    if (ci && ci->ppEnabledExtensionNames) {
        for (uint32_t i = 0u; i < ci->enabledExtensionCount; ++i) {
            if (ci->ppEnabledExtensionNames[i] &&
                strcmp(ci->ppEnabledExtensionNames[i], VK_EXT_METAL_SURFACE_EXTENSION_NAME) == 0) {
                g_mock_icd.saw_metal_surface_enabled = true;
            }
        }
    }
    g_mock_icd.instances_created++;
    *out = (VkInstance)(uintptr_t)0x5100u;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_destroy_inst(VkInstance inst,
                                                    const VkAllocationCallbacks *ac) {
    (void)inst;
    (void)ac;
    g_mock_icd.instances_destroyed++;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_enum_pds(VkInstance inst,
                                                    uint32_t *count,
                                                    VkPhysicalDevice *out) {
    (void)inst;
    if (!out) {
        *count = 1u;
        return VK_SUCCESS;
    }
    if (*count >= 1u) {
        out[0] = (VkPhysicalDevice)(uintptr_t)0x5200u;
        *count = 1u;
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_get_pd_props(VkPhysicalDevice pd,
                                                    VkPhysicalDeviceProperties *props) {
    (void)pd;
    memset(props, 0, sizeof(*props));
    props->apiVersion = g_mock_icd.api_version;
    props->vendorID = 0x1002u;
    props->deviceID = 0x7590u;
    snprintf(props->deviceName, sizeof(props->deviceName), "Mock AMD Radeon RX 9060 XT (RADV GFX1200)");
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_enum_dev_exts(VkPhysicalDevice pd,
                                                         const char *layer,
                                                         uint32_t *count,
                                                         VkExtensionProperties *out) {
    (void)pd;
    (void)layer;
    const char *exts[16];
    uint32_t total = 0u;
    /* Simulate RADV's driconf engine_name="vkd3d" gating VK_NV_cooperative_matrix2. */
    const bool is_vkd3d = (strcmp(g_mock_icd.last_engine_name, "vkd3d") == 0);
    if (is_vkd3d && !g_mock_icd.omit_coop_matrix2) {
        exts[total++] = VK_NV_COOPERATIVE_MATRIX_2_EXTENSION_NAME;
    }
    if (!g_mock_icd.omit_shader_float8) {
        exts[total++] = VK_EXT_SHADER_FLOAT8_EXTENSION_NAME;
    }
    if (!g_mock_icd.omit_amd_coherent_mem) {
        exts[total++] = VK_AMD_DEVICE_COHERENT_MEMORY_EXTENSION_NAME;
    }
    if (!g_mock_icd.omit_ray_query) {
        exts[total++] = VK_KHR_RAY_QUERY_EXTENSION_NAME;
    }
    exts[total++] = VK_KHR_SHADER_BFLOAT16_EXTENSION_NAME;
    exts[total++] = VK_EXT_COOPERATIVE_MATRIX_MAINTENANCE_1_EXTENSION_NAME;
    exts[total++] = VK_EXT_SHADER_REPLICATED_COMPOSITES_EXTENSION_NAME;
    exts[total++] = VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME;

    if (!out) {
        *count = total;
        return VK_SUCCESS;
    }
    uint32_t n = (*count < total) ? *count : total;
    for (uint32_t i = 0u; i < n; ++i) {
        memset(&out[i], 0, sizeof(out[i]));
        snprintf(out[i].extensionName, sizeof(out[i].extensionName), "%s", exts[i]);
        out[i].specVersion = 1u;
    }
    *count = n;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_get_pd_feats2(VkPhysicalDevice pd,
                                                     VkPhysicalDeviceFeatures2 *f2) {
    (void)pd;
    for (VkBaseOutStructure *n = (VkBaseOutStructure *)f2->pNext; n; n = n->pNext) {
        if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_2_FEATURES_NV) {
            VkPhysicalDeviceCooperativeMatrix2FeaturesNV *f =
                (VkPhysicalDeviceCooperativeMatrix2FeaturesNV *)n;
            const VkBool32 v = g_mock_icd.disable_coop_matrix2_feat ? VK_FALSE : VK_TRUE;
            f->cooperativeMatrixWorkgroupScope = v;
            f->cooperativeMatrixFlexibleDimensions = v;
            f->cooperativeMatrixReductions = v;
            f->cooperativeMatrixConversions = v;
            f->cooperativeMatrixPerElementOperations = v;
            f->cooperativeMatrixTensorAddressing = v;
            f->cooperativeMatrixBlockLoads = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT) {
            VkPhysicalDeviceShaderFloat8FeaturesEXT *f =
                (VkPhysicalDeviceShaderFloat8FeaturesEXT *)n;
            const VkBool32 v = g_mock_icd.disable_shader_float8_feat ? VK_FALSE : VK_TRUE;
            f->shaderFloat8 = v;
            f->shaderFloat8CooperativeMatrix = v;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COHERENT_MEMORY_FEATURES_AMD) {
            VkPhysicalDeviceCoherentMemoryFeaturesAMD *f =
                (VkPhysicalDeviceCoherentMemoryFeaturesAMD *)n;
            f->deviceCoherentMemory = g_mock_icd.disable_amd_coherent_mem_feat ? VK_FALSE : VK_TRUE;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR) {
            VkPhysicalDeviceRayQueryFeaturesKHR *f = (VkPhysicalDeviceRayQueryFeaturesKHR *)n;
            f->rayQuery = g_mock_icd.disable_ray_query_feat ? VK_FALSE : VK_TRUE;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_BFLOAT16_FEATURES_KHR) {
            VkPhysicalDeviceShaderBfloat16FeaturesKHR *f =
                (VkPhysicalDeviceShaderBfloat16FeaturesKHR *)n;
            f->shaderBFloat16Type = VK_TRUE;
            f->shaderBFloat16DotProduct = VK_TRUE;
            f->shaderBFloat16CooperativeMatrix = VK_TRUE;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_MAINTENANCE_1_FEATURES_EXT) {
            VkPhysicalDeviceCooperativeMatrixMaintenance1FeaturesEXT *f =
                (VkPhysicalDeviceCooperativeMatrixMaintenance1FeaturesEXT *)n;
            f->cooperativeMatrixProperties2 = VK_TRUE;
            f->cooperativeMatrixReductions = VK_TRUE;
            f->cooperativeMatrixConversions = VK_TRUE;
            f->cooperativeMatrixPerElementOperations = VK_TRUE;
            f->cooperativeMatrixGetCoordinate = VK_TRUE;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_REPLICATED_COMPOSITES_FEATURES_EXT) {
            VkPhysicalDeviceShaderReplicatedCompositesFeaturesEXT *f =
                (VkPhysicalDeviceShaderReplicatedCompositesFeaturesEXT *)n;
            f->shaderReplicatedComposites = VK_TRUE;
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_MAINTENANCE_1_FEATURES_KHR) {
            VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR *f =
                (VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR *)n;
            f->rayTracingMaintenance1 = VK_TRUE;
            f->rayTracingPipelineTraceRaysIndirect2 = VK_TRUE;
        }
    }
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_gipa(VkInstance inst, const char *name) {
    if (!name) return NULL;
    if (inst == VK_NULL_HANDLE) {
        if (strcmp(name, "vkEnumerateInstanceExtensionProperties") == 0)
            return (PFN_vkVoidFunction)mock_enum_inst_exts;
        if (strcmp(name, "vkCreateInstance") == 0)
            return (PFN_vkVoidFunction)mock_create_inst;
        return NULL;
    }
    if (strcmp(name, "vkDestroyInstance") == 0)
        return (PFN_vkVoidFunction)mock_destroy_inst;
    if (strcmp(name, "vkEnumeratePhysicalDevices") == 0)
        return (PFN_vkVoidFunction)mock_enum_pds;
    if (strcmp(name, "vkGetPhysicalDeviceProperties") == 0)
        return (PFN_vkVoidFunction)mock_get_pd_props;
    if (strcmp(name, "vkEnumerateDeviceExtensionProperties") == 0)
        return (PFN_vkVoidFunction)mock_enum_dev_exts;
    if (strcmp(name, "vkGetPhysicalDeviceFeatures2") == 0)
        return (PFN_vkVoidFunction)mock_get_pd_feats2;
    return NULL;
}

static void reset_mock_icd(void) {
    memset(&g_mock_icd, 0, sizeof(g_mock_icd));
    g_mock_icd.api_version = VK_API_VERSION_1_4;
}

static int run_offline_selftest(void) {
    vkd3d_readiness_report_t rep;

    /* 1. Full RDNA 4 / macOS RADV vkd3d profile passes and sends pEngineName="vkd3d" + Vulkan 1.4. */
    reset_mock_icd();
    assert(vkd3d_run_readiness_probe(mock_gipa, -1, &rep) == VK_SUCCESS);
    assert(strcmp(g_mock_icd.last_engine_name, "vkd3d") == 0);
    assert(g_mock_icd.last_app_api_version == VK_API_VERSION_1_4);
    assert(g_mock_icd.saw_metal_surface_enabled);
    assert(rep.ready);
    assert(rep.has_api_1_4 && rep.has_metal_surface);
    assert(rep.has_coop_matrix2_ext && rep.has_coop_matrix2_feat);
    assert(rep.has_shader_float8_ext && rep.has_shader_float8_feat);
    assert(rep.has_amd_coherent_mem_ext && rep.has_amd_coherent_mem_feat);
    assert(rep.has_ray_query_ext && rep.has_ray_query_feat);
    assert(rep.has_bf16_dot_product && rep.has_coop_matrix_maint1 &&
           rep.has_replicated_composites && rep.has_rt_maint1);
    assert(g_mock_icd.instances_created == g_mock_icd.instances_destroyed);

    /* 2. Fail-closed when API version is < 1.4. */
    reset_mock_icd();
    g_mock_icd.api_version = VK_API_VERSION_1_3;
    assert(vkd3d_run_readiness_probe(mock_gipa, -1, &rep) == VK_SUCCESS);
    assert(!rep.has_api_1_4 && !rep.ready);
    assert(g_mock_icd.instances_created == g_mock_icd.instances_destroyed);

    /* 3. Fail-closed when each required extension is individually absent. */
    reset_mock_icd();
    g_mock_icd.omit_metal_surface = true;
    assert(vkd3d_run_readiness_probe(mock_gipa, -1, &rep) == VK_SUCCESS);
    assert(!rep.has_metal_surface && !g_mock_icd.saw_metal_surface_enabled && !rep.ready);
    assert(g_mock_icd.instances_created == g_mock_icd.instances_destroyed);

    reset_mock_icd();
    g_mock_icd.omit_coop_matrix2 = true;
    assert(vkd3d_run_readiness_probe(mock_gipa, -1, &rep) == VK_SUCCESS);
    assert(!rep.has_coop_matrix2_ext && !rep.has_coop_matrix2_feat && !rep.ready);
    assert(g_mock_icd.instances_created == g_mock_icd.instances_destroyed);

    reset_mock_icd();
    g_mock_icd.omit_shader_float8 = true;
    assert(vkd3d_run_readiness_probe(mock_gipa, -1, &rep) == VK_SUCCESS);
    assert(!rep.has_shader_float8_ext && !rep.has_shader_float8_feat && !rep.ready);
    assert(g_mock_icd.instances_created == g_mock_icd.instances_destroyed);

    reset_mock_icd();
    g_mock_icd.omit_amd_coherent_mem = true;
    assert(vkd3d_run_readiness_probe(mock_gipa, -1, &rep) == VK_SUCCESS);
    assert(!rep.has_amd_coherent_mem_ext && !rep.has_amd_coherent_mem_feat && !rep.ready);
    assert(g_mock_icd.instances_created == g_mock_icd.instances_destroyed);

    reset_mock_icd();
    g_mock_icd.omit_ray_query = true;
    assert(vkd3d_run_readiness_probe(mock_gipa, -1, &rep) == VK_SUCCESS);
    assert(!rep.has_ray_query_ext && !rep.has_ray_query_feat && !rep.ready);
    assert(g_mock_icd.instances_created == g_mock_icd.instances_destroyed);

    /* 4. Fail-closed when each required extension is present but its feature bit is VK_FALSE. */
    reset_mock_icd();
    g_mock_icd.disable_coop_matrix2_feat = true;
    assert(vkd3d_run_readiness_probe(mock_gipa, -1, &rep) == VK_SUCCESS);
    assert(rep.has_coop_matrix2_ext && !rep.has_coop_matrix2_feat && !rep.ready);

    reset_mock_icd();
    g_mock_icd.disable_shader_float8_feat = true;
    assert(vkd3d_run_readiness_probe(mock_gipa, -1, &rep) == VK_SUCCESS);
    assert(rep.has_shader_float8_ext && !rep.has_shader_float8_feat && !rep.ready);

    reset_mock_icd();
    g_mock_icd.disable_amd_coherent_mem_feat = true;
    assert(vkd3d_run_readiness_probe(mock_gipa, -1, &rep) == VK_SUCCESS);
    assert(rep.has_amd_coherent_mem_ext && !rep.has_amd_coherent_mem_feat && !rep.ready);

    reset_mock_icd();
    g_mock_icd.disable_ray_query_feat = true;
    assert(vkd3d_run_readiness_probe(mock_gipa, -1, &rep) == VK_SUCCESS);
    assert(rep.has_ray_query_ext && !rep.has_ray_query_feat && !rep.ready);

    puts("PASS vkd3d_rayregen_readiness_test (--offline-selftest: Vulkan 1.4 pEngineName=\"vkd3d\", 5 required extensions + feature rollbacks)");
    return 0;
}

int main(int argc, char **argv) {
    const char *icd_path = NULL;
    int32_t device_index = -1;
    bool offline = false;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--offline-selftest") == 0) {
            offline = true;
        } else if (strcmp(argv[i], "--icd") == 0 && i + 1 < argc) {
            icd_path = argv[++i];
        } else if (strcmp(argv[i], "--device-index") == 0 && i + 1 < argc) {
            device_index = (int32_t)strtol(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--help") == 0) {
            printf("Usage: %s [--offline-selftest | [--icd PATH] [--device-index N]]\n", argv[0]);
            return 0;
        } else if (argv[i][0] != '-' && !icd_path) {
            icd_path = argv[i];
        } else {
            fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            return 2;
        }
    }

    if (offline) {
        return run_offline_selftest();
    }

    const char *candidates[4];
    uint32_t n_cand = 0u;
    if (icd_path) {
        candidates[n_cand++] = icd_path;
    } else {
#ifdef __APPLE__
        candidates[n_cand++] = "/usr/local/lib/libvulkan_radeon.dylib";
        candidates[n_cand++] = "libvulkan.1.dylib";
        candidates[n_cand++] = "libvulkan.dylib";
#else
        candidates[n_cand++] = "libvulkan.so.1";
        candidates[n_cand++] = "libvulkan.so";
#endif
    }

    void *handle = NULL;
    for (uint32_t i = 0u; i < n_cand && !handle; ++i) {
        handle = dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
    }
    if (!handle) {
        fprintf(stderr, "FAIL: could not dlopen Vulkan ICD/loader (%s)\n",
                icd_path ? icd_path : "default search paths");
        return 1;
    }

    PFN_vkGetInstanceProcAddr gipa =
        (PFN_vkGetInstanceProcAddr)dlsym(handle, "vk_icdGetInstanceProcAddr");
    if (!gipa) {
        gipa = (PFN_vkGetInstanceProcAddr)dlsym(handle, "vkGetInstanceProcAddr");
    }
    if (!gipa) {
        fprintf(stderr, "FAIL: missing vk_icdGetInstanceProcAddr / vkGetInstanceProcAddr\n");
        dlclose(handle);
        return 1;
    }

    vkd3d_readiness_report_t rep;
    VkResult r = vkd3d_run_readiness_probe(gipa, device_index, &rep);
    dlclose(handle);
    if (r != VK_SUCCESS) {
        fprintf(stderr, "FAIL: readiness probe returned VkResult %d\n", (int)r);
        return 1;
    }

    print_report(&rep);
    return rep.ready ? 0 : 1;
}
