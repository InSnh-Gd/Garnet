#pragma once
#include <vulkan/vulkan.h>

static inline void rdna4mtl4_record_timestamp(VkCommandBuffer command, VkQueryPool pool, uint32_t index,
                                             VkBuffer destination, VkDeviceSize offset,
                                             PFN_vkCmdWriteTimestamp2 write_timestamp,
                                             PFN_vkCmdCopyQueryPoolResults copy_results) {
    vkCmdResetQueryPool(command, pool, index, 1);
    write_timestamp(command, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, pool, index);
    copy_results(command, pool, index, 1, destination, offset, sizeof(uint64_t),
        VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
}
