#pragma once

#include "garnet_vt_import.h"

struct garnet_vt_surface_image {
    struct garnet_vt_frame frame;
    VkDeviceMemory backing;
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

VkResult garnet_vt_import_surface_image(const struct garnet_video_device *device, struct garnet_vt_import_device *imports,
                                       const struct garnet_vt_surface *surface, VkExtent2D codedExtent,
                                       const VkVideoProfileInfoKHR *profile,
                                       VkCommandBuffer videoCommands, VkCommandBuffer transferCommands,
                                       bool toSurface, struct garnet_vt_surface_image *picture);
VkResult garnet_vt_destroy_surface_image(const struct garnet_video_device *device, struct garnet_vt_import_device *imports,
                                        struct garnet_vt_surface_image *picture, uint64_t timeout);
VkResult garnet_vt_create_dpb(const struct garnet_video_device *device, const VkVideoProfileInfoKHR *profile,
                              VkExtent2D extent, VkFormat format, uint32_t layers, bool encode, struct garnet_vt_dpb_image *dpb);
VkResult garnet_vt_record_dpb(const struct garnet_video_device *device, const struct garnet_vt_dpb_image *dpb,
                              VkCommandBuffer commands);
void garnet_vt_destroy_dpb(const struct garnet_video_device *device, struct garnet_vt_dpb_image *dpb);
