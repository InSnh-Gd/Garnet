#include "garnet_fsr3_pipeline.h"
#include "garnet_fsr3_jobs.h"

#include <framegeneration/fsr3/include/ffx_opticalflow.h>

#include <cassert>
#include <cstdio>
#include <cwchar>
#include <vector>

static garnet_fsr3_shader_layout read_layout(const char *path) {
    FILE *file = fopen(path, "rb");
    assert(file && fseek(file, 0, SEEK_END) == 0);
    const long length = ftell(file);
    assert(length > 0 && length % sizeof(uint32_t) == 0 && fseek(file, 0, SEEK_SET) == 0);
    std::vector<uint32_t> code(static_cast<size_t>(length) / sizeof(uint32_t));
    assert(fread(code.data(), sizeof(uint32_t), code.size(), file) == code.size() && fclose(file) == 0);
    garnet_fsr3_shader_layout layout;
    assert(garnet_fsr3_reflect(code.data(), static_cast<size_t>(length), &layout));
    return layout;
}

static void test_interpolation_job_addresses_counters_and_mips(const garnet_fsr3_shader_layout &layout) {
    FfxPipelineState pipeline = {};
    FfxComputeJobDescription job = {};
    assert(garnet_fsr3_pipeline_bindings(layout, pipeline));
    job.pipeline = &pipeline;
    job.uavTextures[0].resource.internalIndex = 72;
    job.uavTextures[0].mip = 3;
    job.uavBuffers[0].resource.internalIndex = 42;
    job.uavBuffers[0].offset = 16;
    job.uavBuffers[0].size = 8;
    uint32_t constants[48] = {0x1234};
    job.cbs[0] = {48, constants};
    struct Resolved {
        uint32_t mip;
        uint32_t offset, length;
        size_t constant_length;
    } capture{};
    const garnet_fsr3_job_resources resources{
        &capture,
        [](void *context, const garnet_fsr3_binding &binding, FfxResourceInternal resource, uint32_t mip, garnet_fx_image_t *image) {
            if (resource.internalIndex == 72 && binding.slot == 68) static_cast<Resolved *>(context)->mip = mip;
            image->view = reinterpret_cast<VkImageView>(uintptr_t(1 + resource.internalIndex));
            return VK_SUCCESS;
        },
        [](void *context, const garnet_fsr3_binding &binding, FfxResourceInternal resource, uint32_t offset, uint32_t range, VkDescriptorBufferInfo *buffer) {
            assert(resource.internalIndex == 42 && binding.slot == 69);
            auto *capture = static_cast<Resolved *>(context);
            capture->offset = offset;
            capture->length = range;
            *buffer = {reinterpret_cast<VkBuffer>(uintptr_t(7)), 256 + offset, range};
            return VK_SUCCESS;
        },
        [](void *context, const garnet_fsr3_binding &, const void *data, size_t length, VkDescriptorBufferInfo *buffer) {
            assert(*static_cast<const uint32_t *>(data) == 0x1234);
            static_cast<Resolved *>(context)->constant_length = length;
            *buffer = {reinterpret_cast<VkBuffer>(uintptr_t(8)), 0, length};
            return VK_SUCCESS;
        },
        {},
    };
    garnet_fsr3_argument arguments[GARNET_FSR3_MAX_BINDINGS] = {};
    assert(garnet_fsr3_job_arguments(layout, job, resources, arguments) == VK_SUCCESS);
    assert(capture.mip == 3 && capture.offset == 16 && capture.length == 8 && capture.constant_length == 192);
    for (uint32_t index = 0; index < layout.binding_count; ++index) {
        if (layout.bindings[index].slot != 69) continue;
        assert(arguments[index].type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
        assert(arguments[index].buffer.offset == 272 && arguments[index].buffer.range == 8);
    }
    job.cbs[0].num32BitEntries = 1;
    assert(garnet_fsr3_job_arguments(layout, job, resources, arguments) == VK_ERROR_INITIALIZATION_FAILED);
}

static void test_jobs_keep_staged_constants_and_stop_on_first_error(void) {
    garnet_fsr3_jobs queue;
    FfxInterface backend = {};
    queue.attach(backend);
    FfxPipelineState pipeline = {};
    pipeline.constCount = 1;
    FfxGpuJobDescription compute = {};
    compute.jobType = FFX_GPU_JOB_COMPUTE;
    compute.computeJobDescriptor.pipeline = &pipeline;
    uint32_t constant = 42;
    auto &staged = compute.computeJobDescriptor.cbs[0];
    assert(backend.fpStageConstantBufferDataFunc(&backend, &constant, sizeof constant, &staged) == FFX_OK);
    constant = 17;
    assert(backend.fpScheduleGpuJob(&backend, &compute) == FFX_OK);
    assert(backend.fpStageConstantBufferDataFunc(&backend, &constant, sizeof constant, &staged) == FFX_OK);
    assert(backend.fpScheduleGpuJob(&backend, &compute) == FFX_OK);
    FfxGpuJobDescription clear = {};
    clear.jobType = FFX_GPU_JOB_CLEAR_FLOAT;
    assert(backend.fpScheduleGpuJob(&backend, &clear) == FFX_OK);

    unsigned recorded = 0;
    auto record = [&recorded](const FfxGpuJobDescription &job) {
        if (recorded++ == 0) {
            assert(job.jobType == FFX_GPU_JOB_COMPUTE && *job.computeJobDescriptor.cbs[0].data == 42);
            return VK_SUCCESS;
        }
        assert(job.jobType == FFX_GPU_JOB_COMPUTE && *job.computeJobDescriptor.cbs[0].data == 17);
        return VK_ERROR_DEVICE_LOST;
    };
    assert(queue.record(record) == VK_ERROR_DEVICE_LOST && recorded == 2);
    assert(queue.record(record) == VK_ERROR_DEVICE_LOST && recorded == 2);
    queue.reset();
    assert(backend.fpScheduleGpuJob(&backend, &clear) == FFX_OK);
    assert(queue.record([](const FfxGpuJobDescription &job) {
        assert(job.jobType == FFX_GPU_JOB_CLEAR_FLOAT);
        return VK_SUCCESS;
    }) == VK_SUCCESS);
}

int main(int argc, char **argv) {
    assert(argc >= 3);
    test_jobs_keep_staged_constants_and_stop_on_first_error();
    garnet_fsr3_pipeline_variant search;
    assert(!garnet_fsr3_pipeline_select(FFX_EFFECT_OPTICALFLOW, FFX_OPTICALFLOW_PASS_COMPUTE_OPTICAL_FLOW_ADVANCED_V5,
                                       0, 0, search));
    assert(garnet_fsr3_pipeline_select(FFX_EFFECT_OPTICALFLOW, FFX_OPTICALFLOW_PASS_COMPUTE_OPTICAL_FLOW_ADVANCED_V5,
                                      0, 32, search));
    assert(search.subgroup_size == 32 && search.require_full_subgroups);
    assert(garnet_fsr3_pipeline_select(FFX_EFFECT_OPTICALFLOW, FFX_OPTICALFLOW_PASS_PREPARE_LUMA, 0, 32, search));
    assert(search.subgroup_size == 0 && !search.require_full_subgroups);
    auto framegen = read_layout(argv[1]);
    FfxPipelineState pipeline = {};
    assert(garnet_fsr3_pipeline_bindings(framegen, pipeline));
    assert(pipeline.uavBufferCount == 1 && pipeline.srvBufferCount == 0);
    assert(pipeline.uavBufferBindings[0].slotIndex == 69);
    assert(wcscmp(pipeline.uavBufferBindings[0].name, L"rw_counters") == 0);
    assert(pipeline.uavTextureCount == 1 && pipeline.uavTextureBindings[0].slotIndex == 68);
    test_interpolation_job_addresses_counters_and_mips(framegen);

    auto upscale = read_layout(argv[2]);
    assert(garnet_fsr3_pipeline_bindings(upscale, pipeline));
    assert(pipeline.uavBufferCount == 0 && pipeline.constCount == 1);
    assert(pipeline.constantBufferBindings[0].slotIndex == 128);

    upscale.bindings[0].name[0] = '\0';
    assert(!garnet_fsr3_pipeline_bindings(upscale, pipeline));
    for (int index = 3; index < argc; ++index) {
        assert(garnet_fsr3_pipeline_bindings(read_layout(argv[index]), pipeline));
    }
    printf("Translated %d reflected HLSL layouts into FidelityFX pipeline bindings\n", argc - 3);
}
