#pragma once

#include "garnet_vt_import.h"

#define GARNET_VT_OUTPUT_POOL_SIZE 2u

struct garnet_vt_optimal_image {
    VkImage image;
    VkDeviceMemory backing;
    VkImageView view;
    VkVideoPictureResourceInfoKHR resource;
    VkFormat format;
    VkExtent2D extent;
    VkImageLayout layout;
    bool toSurface;
};

struct garnet_vt_output_pool {
    struct garnet_vt_optimal_image slots[GARNET_VT_OUTPUT_POOL_SIZE];
    uint32_t next;
    VkFormat format;
    VkExtent2D extent;
    bool toSurface;
};

struct garnet_vt_surface_image {
    struct garnet_vt_frame frame;
    struct garnet_vt_optimal_image *optimal;
    VkVideoPictureResourceInfoKHR resource;
};

struct garnet_vt_dpb_image {
    VkImage image;
    VkDeviceMemory backing;
    VkImageView view;
    uint32_t layers;
    bool encode;
    VkVideoPictureResourceInfoKHR pictures[17];
};

VkResult garnet_vt_create_optimal_image(const struct garnet_video_device *device, const VkVideoProfileInfoKHR *profile,
                                        VkExtent2D codedExtent, VkFormat format, bool toSurface,
                                        struct garnet_vt_optimal_image *out);
void garnet_vt_destroy_optimal_image(const struct garnet_video_device *device, struct garnet_vt_optimal_image *image);

VkResult garnet_vt_output_pool_acquire(const struct garnet_video_device *device, struct garnet_vt_output_pool *pool,
                                       VkFormat format, VkExtent2D codedExtent, const VkVideoProfileInfoKHR *profile,
                                       bool toSurface, struct garnet_vt_optimal_image **out);
void garnet_vt_destroy_output_pool(const struct garnet_video_device *device, struct garnet_vt_output_pool *pool);

VkResult garnet_vt_record_image_transition(const struct garnet_video_device *device, VkCommandBuffer commands,
                                           VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout,
                                           VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
                                           VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess);

VkResult garnet_vt_prepare_pooled_surface(const struct garnet_video_device *device, struct garnet_vt_import_device *imports,
                                          struct garnet_vt_output_pool *pool, const struct garnet_vt_surface *surface,
                                          VkExtent2D codedExtent, const VkVideoProfileInfoKHR *profile,
                                          VkCommandBuffer videoCommands, VkCommandBuffer transferCommands,
                                          bool toSurface, struct garnet_vt_surface_image *picture);
VkResult garnet_vt_prepare_optimal_download(const struct garnet_video_device *device, struct garnet_vt_import_device *imports,
                                            struct garnet_vt_optimal_image *optimal, const struct garnet_vt_surface *surface,
                                            VkCommandBuffer transferCommands, VkImageLayout sourceLayout,
                                            struct garnet_vt_surface_image *picture);
VkResult garnet_vt_retire_surface_image(struct garnet_vt_import_device *imports,
                                        struct garnet_vt_surface_image *picture, uint64_t timeout);

VkResult garnet_vt_create_dpb(const struct garnet_video_device *device, const VkVideoProfileInfoKHR *profile,
                              VkExtent2D extent, VkFormat format, uint32_t layers, bool encode, struct garnet_vt_dpb_image *dpb);
VkResult garnet_vt_record_dpb(const struct garnet_video_device *device, const struct garnet_vt_dpb_image *dpb,
                              VkCommandBuffer commands);
void garnet_vt_destroy_dpb(const struct garnet_video_device *device, struct garnet_vt_dpb_image *dpb);
