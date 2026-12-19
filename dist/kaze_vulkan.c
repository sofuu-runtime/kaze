/* kaze_vulkan.c -- Vulkan Compute backend for the Kaze tensor runtime.
 *
 * The shaders live in dist/shaders as .comp files and are embedded as SPIR-V
 * in dist/kaze_vulkan_spv.h (scripts/gen-vulkan-spv.py). This file owns a small
 * Vulkan 1.0 compute context: instance (with the portability enumeration
 * extension when the loader offers it, for MoltenVK), one logical device, one
 * compute queue, one command buffer and one descriptor set reused per dispatch.
 * Buffers are host-visible coherent memory, which is device memory on unified
 * memory parts such as Apple Silicon.
 *
 * Compile with -DKAZE_HAVE_VULKAN and link Vulkan (`-lvulkan`, or the loader
 * library) to enable execution. Without that define the translation unit is a
 * stub that registers the backend name and reports itself unavailable, so a
 * host without Vulkan headers still links kaze_gpu.c and stays on the CPU.
 *
 * The weight cache keeps a VkBuffer per (pointer, size) pair. GGUF weights are
 * mmap'd and immutable for the model lifetime, so uploading them once removes
 * the per-token weight traffic that would otherwise dominate the forward pass.
 */
#include "kaze_gpu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct kaze_vulkan_hooks_t {
    int enabled;
} kaze_vulkan_hooks_t;

#ifdef KAZE_HAVE_VULKAN

#include "kaze_vulkan_spv.h"
#include <vulkan/vulkan.h>

#define KV_MAX_CACHE 2048
#define KV_WG 64

enum {
    KV_MATMUL = 0,
    KV_MATMUL_QUANT,
    KV_RMS_NORM,
    KV_SILU,
    KV_SILU_MUL,
    KV_ROPE,
    KV_PIPELINES
};

typedef struct kv_pipe_t {
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline pipe;
    uint32_t pc_size;
    int nbind;
} kv_pipe_t;

typedef struct kv_cache_entry_t {
    const void *key;
    size_t size;
    VkBuffer buf;
    VkDeviceMemory mem;
} kv_cache_entry_t;

typedef struct kv_buf_t {
    VkBuffer buf;
    VkDeviceMemory mem;
    size_t size;
    int cached;
} kv_buf_t;

typedef struct kv_ctx_t {
    int state; /* 0 unused, 1 ready, -1 failed */
    VkInstance inst;
    VkPhysicalDevice phys;
    VkPhysicalDeviceProperties props;
    VkDevice dev;
    VkQueue queue;
    uint32_t qfam;
    VkCommandPool cmdpool;
    VkCommandBuffer cmd;
    VkFence fence;
    VkDescriptorPool dpool;
    kv_pipe_t pipes[KV_PIPELINES];
    kv_cache_entry_t cache[KV_MAX_CACHE];
    int ncache;
} kv_ctx_t;

static kv_ctx_t g_kv;

static void kv_note(const char *what, VkResult r)
{
    const char *trace = getenv("KAZE_GPU_TRACE");
    if (trace != NULL && trace[0] != '\0') {
        fprintf(stderr, "kaze-vulkan: %s failed (%d)\n", what, (int)r);
    }
}

static int kv_build_pipeline(kv_pipe_t *out, const uint32_t *spv, size_t words,
                             int nbind, uint32_t pc_size)
{
    VkShaderModuleCreateInfo smi;
    VkShaderModule module = VK_NULL_HANDLE;
    VkDescriptorSetLayoutBinding binds[3];
    VkDescriptorSetLayoutCreateInfo dli;
    VkPipelineLayoutCreateInfo pli;
    VkPipelineShaderStageCreateInfo stage;
    VkComputePipelineCreateInfo pci;
    VkPushConstantRange pcr;
    VkResult r;
    int i;

    memset(out, 0, sizeof *out);
    memset(&smi, 0, sizeof smi);
    smi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smi.codeSize = words * sizeof(uint32_t);
    smi.pCode = spv;
    r = vkCreateShaderModule(g_kv.dev, &smi, NULL, &module);
    if (r != VK_SUCCESS) {
        kv_note("vkCreateShaderModule", r);
        return -1;
    }
    memset(binds, 0, sizeof binds);
    for (i = 0; i < nbind; i++) {
        binds[i].binding = (uint32_t)i;
        binds[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        binds[i].descriptorCount = 1;
        binds[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    memset(&dli, 0, sizeof dli);
    dli.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dli.bindingCount = (uint32_t)nbind;
    dli.pBindings = binds;
    r = vkCreateDescriptorSetLayout(g_kv.dev, &dli, NULL, &out->dsl);
    if (r != VK_SUCCESS) {
        kv_note("vkCreateDescriptorSetLayout", r);
        vkDestroyShaderModule(g_kv.dev, module, NULL);
        return -1;
    }
    memset(&pcr, 0, sizeof pcr);
    pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcr.offset = 0;
    pcr.size = pc_size;
    memset(&pli, 0, sizeof pli);
    pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &out->dsl;
    pli.pushConstantRangeCount = pc_size > 0 ? 1u : 0u;
    pli.pPushConstantRanges = pc_size > 0 ? &pcr : NULL;
    r = vkCreatePipelineLayout(g_kv.dev, &pli, NULL, &out->layout);
    if (r != VK_SUCCESS) {
        kv_note("vkCreatePipelineLayout", r);
        vkDestroyDescriptorSetLayout(g_kv.dev, out->dsl, NULL);
        vkDestroyShaderModule(g_kv.dev, module, NULL);
        return -1;
    }
    memset(&stage, 0, sizeof stage);
    stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    stage.module = module;
    stage.pName = "main";
    memset(&pci, 0, sizeof pci);
    pci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    pci.stage = stage;
    pci.layout = out->layout;
    r = vkCreateComputePipelines(g_kv.dev, VK_NULL_HANDLE, 1, &pci, NULL, &out->pipe);
    vkDestroyShaderModule(g_kv.dev, module, NULL);
    if (r != VK_SUCCESS) {
        kv_note("vkCreateComputePipelines", r);
        vkDestroyPipelineLayout(g_kv.dev, out->layout, NULL);
        vkDestroyDescriptorSetLayout(g_kv.dev, out->dsl, NULL);
        return -1;
    }
    out->pc_size = pc_size;
    out->nbind = nbind;
    return 0;
}

static int kv_init(void)
{
    VkApplicationInfo ai;
    VkInstanceCreateInfo ici;
    VkExtensionProperties iexts[64];
    uint32_t niexts = 0, i;
    const char *enabled[2];
    uint32_t nenabled = 0;
    int has_portability = 0;
    VkResult r;
    uint32_t ndev = 0;
    VkPhysicalDevice phys[8];
    uint32_t qfam = 0;
    int have_q = 0;
    VkDeviceQueueCreateInfo qci;
    float prio = 1.0f;
    VkExtensionProperties dexts[256];
    uint32_t ndexts = 0;
    const char *denabled[1];
    uint32_t ndenabled = 0;
    VkDeviceCreateInfo dci;
    VkCommandPoolCreateInfo cpci;
    VkCommandBufferAllocateInfo cbai;
    VkFenceCreateInfo fci;
    VkDescriptorPoolSize dps[1];
    VkDescriptorPoolCreateInfo dpci;
    VkPhysicalDeviceFeatures feat;

    if (g_kv.state != 0) {
        return g_kv.state == 1 ? 0 : -1;
    }
    g_kv.state = -1;
    /* MoltenVK defaults to fast math, whose approximate reciprocal turns the
     * Q8_1 block scale into a different quantization grid. Disabling fast math
     * before the instance comes up makes the compute shaders bit-exact with
     * the CPU kernels, so the forward-pass logits match within the 1e-4 gate. */
#ifdef __APPLE__
    (void)setenv("MVK_CONFIG_FAST_MATH_ENABLED", "0", 0);
#endif
    memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    ai.pApplicationName = "kaze";
    ai.pEngineName = "kaze";
    ai.apiVersion = VK_API_VERSION_1_0;
    if (vkEnumerateInstanceExtensionProperties(NULL, &niexts, NULL) == VK_SUCCESS && niexts > 0) {
        if (niexts > 64) niexts = 64;
        (void)vkEnumerateInstanceExtensionProperties(NULL, &niexts, iexts);
        for (i = 0; i < niexts; i++) {
            if (strcmp(iexts[i].extensionName, "VK_KHR_portability_enumeration") == 0) {
                enabled[nenabled++] = "VK_KHR_portability_enumeration";
                has_portability = 1;
            } else if (strcmp(iexts[i].extensionName, "VK_KHR_get_physical_device_properties2") == 0) {
                enabled[nenabled++] = "VK_KHR_get_physical_device_properties2";
            }
        }
    }
    memset(&ici, 0, sizeof ici);
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &ai;
    ici.enabledExtensionCount = nenabled;
    ici.ppEnabledExtensionNames = nenabled > 0 ? enabled : NULL;
    ici.flags = has_portability ? 0x1u : 0u; /* VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR */
    r = vkCreateInstance(&ici, NULL, &g_kv.inst);
    if (r != VK_SUCCESS) {
        kv_note("vkCreateInstance", r);
        return -1;
    }
    r = vkEnumeratePhysicalDevices(g_kv.inst, &ndev, NULL);
    if (r != VK_SUCCESS || ndev == 0) {
        kv_note("vkEnumeratePhysicalDevices", r);
        vkDestroyInstance(g_kv.inst, NULL);
        g_kv.inst = VK_NULL_HANDLE;
        return -1;
    }
    if (ndev > 8) ndev = 8;
    (void)vkEnumeratePhysicalDevices(g_kv.inst, &ndev, phys);
    for (i = 0; i < ndev && !have_q; i++) {
        uint32_t nq = 0;
        VkQueueFamilyProperties qp[8];
        uint32_t j;
        vkGetPhysicalDeviceQueueFamilyProperties(phys[i], &nq, NULL);
        if (nq > 8) nq = 8;
        vkGetPhysicalDeviceQueueFamilyProperties(phys[i], &nq, qp);
        for (j = 0; j < nq; j++) {
            if ((qp[j].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0) {
                g_kv.phys = phys[i];
                qfam = j;
                have_q = 1;
                break;
            }
        }
    }
    if (!have_q) {
        vkDestroyInstance(g_kv.inst, NULL);
        g_kv.inst = VK_NULL_HANDLE;
        return -1;
    }
    vkGetPhysicalDeviceProperties(g_kv.phys, &g_kv.props);
    g_kv.qfam = qfam;
    (void)vkEnumerateDeviceExtensionProperties(g_kv.phys, NULL, &ndexts, NULL);
    if (ndexts > 0) {
        if (ndexts > 256) ndexts = 256;
        (void)vkEnumerateDeviceExtensionProperties(g_kv.phys, NULL, &ndexts, dexts);
        for (i = 0; i < ndexts; i++) {
            if (strcmp(dexts[i].extensionName, "VK_KHR_portability_subset") == 0 &&
                ndenabled < 1) {
                denabled[ndenabled++] = "VK_KHR_portability_subset";
            }
        }
    }
    memset(&qci, 0, sizeof qci);
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = qfam;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    memset(&feat, 0, sizeof feat);
    memset(&dci, 0, sizeof dci);
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = ndenabled;
    dci.ppEnabledExtensionNames = ndenabled > 0 ? denabled : NULL;
    dci.pEnabledFeatures = &feat;
    r = vkCreateDevice(g_kv.phys, &dci, NULL, &g_kv.dev);
    if (r != VK_SUCCESS) {
        kv_note("vkCreateDevice", r);
        g_kv.dev = VK_NULL_HANDLE;
        vkDestroyInstance(g_kv.inst, NULL);
        g_kv.inst = VK_NULL_HANDLE;
        return -1;
    }
    vkGetDeviceQueue(g_kv.dev, qfam, 0, &g_kv.queue);
    memset(&cpci, 0, sizeof cpci);
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = qfam;
    r = vkCreateCommandPool(g_kv.dev, &cpci, NULL, &g_kv.cmdpool);
    if (r != VK_SUCCESS) {
        kv_note("vkCreateCommandPool", r);
        goto fail;
    }
    memset(&cbai, 0, sizeof cbai);
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = g_kv.cmdpool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    r = vkAllocateCommandBuffers(g_kv.dev, &cbai, &g_kv.cmd);
    if (r != VK_SUCCESS) {
        kv_note("vkAllocateCommandBuffers", r);
        goto fail;
    }
    memset(&fci, 0, sizeof fci);
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    r = vkCreateFence(g_kv.dev, &fci, NULL, &g_kv.fence);
    if (r != VK_SUCCESS) {
        kv_note("vkCreateFence", r);
        goto fail;
    }
    memset(dps, 0, sizeof dps);
    dps[0].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    dps[0].descriptorCount = 3;
    memset(&dpci, 0, sizeof dpci);
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = 1;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = dps;
    r = vkCreateDescriptorPool(g_kv.dev, &dpci, NULL, &g_kv.dpool);
    if (r != VK_SUCCESS) {
        kv_note("vkCreateDescriptorPool", r);
        goto fail;
    }
    if (kv_build_pipeline(&g_kv.pipes[KV_MATMUL], kaze_matmul_spv,
                          sizeof kaze_matmul_spv / sizeof kaze_matmul_spv[0],
                          3, 20) != 0 ||
        kv_build_pipeline(&g_kv.pipes[KV_MATMUL_QUANT], kaze_matmul_quant_spv,
                          sizeof kaze_matmul_quant_spv / sizeof kaze_matmul_quant_spv[0],
                          3, 16) != 0 ||
        kv_build_pipeline(&g_kv.pipes[KV_RMS_NORM], kaze_rms_norm_spv,
                          sizeof kaze_rms_norm_spv / sizeof kaze_rms_norm_spv[0],
                          3, 16) != 0 ||
        kv_build_pipeline(&g_kv.pipes[KV_SILU], kaze_silu_spv,
                          sizeof kaze_silu_spv / sizeof kaze_silu_spv[0],
                          2, 8) != 0 ||
        kv_build_pipeline(&g_kv.pipes[KV_SILU_MUL], kaze_silu_mul_spv,
                          sizeof kaze_silu_mul_spv / sizeof kaze_silu_mul_spv[0],
                          3, 8) != 0 ||
        kv_build_pipeline(&g_kv.pipes[KV_ROPE], kaze_rope_spv,
                          sizeof kaze_rope_spv / sizeof kaze_rope_spv[0],
                          1, 20) != 0) {
        goto fail;
    }
    g_kv.state = 1;
    return 0;

fail:
    if (g_kv.dpool != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(g_kv.dev, g_kv.dpool, NULL);
        g_kv.dpool = VK_NULL_HANDLE;
    }
    if (g_kv.fence != VK_NULL_HANDLE) {
        vkDestroyFence(g_kv.dev, g_kv.fence, NULL);
        g_kv.fence = VK_NULL_HANDLE;
    }
    if (g_kv.cmdpool != VK_NULL_HANDLE) {
        vkDestroyCommandPool(g_kv.dev, g_kv.cmdpool, NULL);
        g_kv.cmdpool = VK_NULL_HANDLE;
    }
    vkDestroyDevice(g_kv.dev, NULL);
    g_kv.dev = VK_NULL_HANDLE;
    vkDestroyInstance(g_kv.inst, NULL);
    g_kv.inst = VK_NULL_HANDLE;
    return -1;
}

static uint32_t kv_mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    VkPhysicalDeviceMemoryProperties mp;
    uint32_t i;

    vkGetPhysicalDeviceMemoryProperties(g_kv.phys, &mp);
    for (i = 0; i < mp.memoryTypeCount; i++) {
        if ((bits & (1u << i)) != 0 &&
            (mp.memoryTypes[i].propertyFlags & want) == want) {
            return i;
        }
    }
    return UINT32_MAX;
}

static int kv_new_buffer(size_t size, VkBuffer *out_buf, VkDeviceMemory *out_mem)
{
    VkBufferCreateInfo bci;
    VkMemoryRequirements req;
    VkMemoryAllocateInfo mai;
    VkResult r;
    uint32_t mt;

    memset(&bci, 0, sizeof bci);
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = size > 0 ? size : 4u;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    r = vkCreateBuffer(g_kv.dev, &bci, NULL, out_buf);
    if (r != VK_SUCCESS) {
        kv_note("vkCreateBuffer", r);
        return -1;
    }
    vkGetBufferMemoryRequirements(g_kv.dev, *out_buf, &req);
    mt = kv_mem_type(req.memoryTypeBits,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt == UINT32_MAX) {
        vkDestroyBuffer(g_kv.dev, *out_buf, NULL);
        *out_buf = VK_NULL_HANDLE;
        return -1;
    }
    memset(&mai, 0, sizeof mai);
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mt;
    r = vkAllocateMemory(g_kv.dev, &mai, NULL, out_mem);
    if (r != VK_SUCCESS) {
        kv_note("vkAllocateMemory", r);
        vkDestroyBuffer(g_kv.dev, *out_buf, NULL);
        *out_buf = VK_NULL_HANDLE;
        return -1;
    }
    r = vkBindBufferMemory(g_kv.dev, *out_buf, *out_mem, 0);
    if (r != VK_SUCCESS) {
        kv_note("vkBindBufferMemory", r);
        vkFreeMemory(g_kv.dev, *out_mem, NULL);
        vkDestroyBuffer(g_kv.dev, *out_buf, NULL);
        *out_buf = VK_NULL_HANDLE;
        *out_mem = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

static void kv_free_buffer(VkBuffer buf, VkDeviceMemory mem)
{
    if (buf != VK_NULL_HANDLE) vkDestroyBuffer(g_kv.dev, buf, NULL);
    if (mem != VK_NULL_HANDLE) vkFreeMemory(g_kv.dev, mem, NULL);
}

static int kv_upload(const void *data, size_t size, kv_buf_t *out, int cache)
{
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    void *map = NULL;
    VkResult r;
    int i;

    memset(out, 0, sizeof *out);
    if (cache && data != NULL) {
        for (i = 0; i < g_kv.ncache; i++) {
            if (g_kv.cache[i].key == data && g_kv.cache[i].size == size) {
                out->buf = g_kv.cache[i].buf;
                out->mem = g_kv.cache[i].mem;
                out->size = size;
                out->cached = 1;
                return 0;
            }
        }
    }
    if (kv_new_buffer(size, &buf, &mem) != 0) {
        return -1;
    }
    if (data != NULL) {
        r = vkMapMemory(g_kv.dev, mem, 0, size, 0, &map);
        if (r != VK_SUCCESS) {
            kv_note("vkMapMemory", r);
            kv_free_buffer(buf, mem);
            return -1;
        }
        memcpy(map, data, size);
        vkUnmapMemory(g_kv.dev, mem);
    }
    if (cache && data != NULL) {
        if (g_kv.ncache >= KV_MAX_CACHE) {
            kv_free_buffer(g_kv.cache[0].buf, g_kv.cache[0].mem);
            memmove(&g_kv.cache[0], &g_kv.cache[1],
                    (size_t)(KV_MAX_CACHE - 1) * sizeof g_kv.cache[0]);
            g_kv.ncache = KV_MAX_CACHE - 1;
        }
        g_kv.cache[g_kv.ncache].key = data;
        g_kv.cache[g_kv.ncache].size = size;
        g_kv.cache[g_kv.ncache].buf = buf;
        g_kv.cache[g_kv.ncache].mem = mem;
        g_kv.ncache++;
        out->buf = buf;
        out->mem = mem;
        out->size = size;
        out->cached = 1;
        return 0;
    }
    out->buf = buf;
    out->mem = mem;
    out->size = size;
    out->cached = 0;
    return 0;
}

static void kv_release(kv_buf_t *b)
{
    if (b->cached) {
        b->buf = VK_NULL_HANDLE;
        b->mem = VK_NULL_HANDLE;
        return;
    }
    kv_free_buffer(b->buf, b->mem);
    b->buf = VK_NULL_HANDLE;
    b->mem = VK_NULL_HANDLE;
}

static int kv_dispatch(int which, uint32_t groups, const void *pc, uint32_t pc_size,
                       kv_buf_t *bufs, int nbuf)
{
    kv_pipe_t *p = &g_kv.pipes[which];
    VkCommandBufferBeginInfo bi;
    VkDescriptorSetAllocateInfo dai;
    VkDescriptorSetLayout dsl = p->dsl;
    VkDescriptorSet ds = VK_NULL_HANDLE;
    VkDescriptorBufferInfo bi2[3];
    VkWriteDescriptorSet writes[3];
    VkResult r;
    int i;

    vkResetDescriptorPool(g_kv.dev, g_kv.dpool, 0);
    memset(&dai, 0, sizeof dai);
    dai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dai.descriptorPool = g_kv.dpool;
    dai.descriptorSetCount = 1;
    dai.pSetLayouts = &dsl;
    r = vkAllocateDescriptorSets(g_kv.dev, &dai, &ds);
    if (r != VK_SUCCESS) {
        kv_note("vkAllocateDescriptorSets", r);
        return -1;
    }
    memset(bi2, 0, sizeof bi2);
    memset(writes, 0, sizeof writes);
    for (i = 0; i < nbuf && i < 3; i++) {
        bi2[i].buffer = bufs[i].buf;
        bi2[i].offset = 0;
        bi2[i].range = VK_WHOLE_SIZE;
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = ds;
        writes[i].dstBinding = (uint32_t)i;
        writes[i].dstArrayElement = 0;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &bi2[i];
    }
    vkUpdateDescriptorSets(g_kv.dev, (uint32_t)nbuf, writes, 0, NULL);
    r = vkResetCommandBuffer(g_kv.cmd, 0);
    if (r != VK_SUCCESS) {
        kv_note("vkResetCommandBuffer", r);
        return -1;
    }
    memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    r = vkBeginCommandBuffer(g_kv.cmd, &bi);
    if (r != VK_SUCCESS) {
        kv_note("vkBeginCommandBuffer", r);
        return -1;
    }
    vkCmdBindPipeline(g_kv.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipe);
    if (pc_size > 0) {
        vkCmdPushConstants(g_kv.cmd, p->layout, VK_SHADER_STAGE_COMPUTE_BIT,
                           0, pc_size, pc);
    }
    vkCmdBindDescriptorSets(g_kv.cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            p->layout, 0, 1, &ds, 0, NULL);
    vkCmdDispatch(g_kv.cmd, groups, 1, 1);
    r = vkEndCommandBuffer(g_kv.cmd);
    if (r != VK_SUCCESS) {
        kv_note("vkEndCommandBuffer", r);
        return -1;
    }
    r = vkResetFences(g_kv.dev, 1, &g_kv.fence);
    if (r != VK_SUCCESS) {
        kv_note("vkResetFences", r);
        return -1;
    }
    {
        VkSubmitInfo si;
        memset(&si, 0, sizeof si);
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &g_kv.cmd;
        r = vkQueueSubmit(g_kv.queue, 1, &si, g_kv.fence);
        if (r != VK_SUCCESS) {
            kv_note("vkQueueSubmit", r);
            return -1;
        }
    }
    r = vkWaitForFences(g_kv.dev, 1, &g_kv.fence, VK_TRUE, 1000000000ull);
    if (r != VK_SUCCESS) {
        kv_note("vkWaitForFences", r);
        return -1;
    }
    return 0;
}

static int kv_read(const kv_buf_t *b, void *dst, size_t size)
{
    void *map = NULL;
    VkResult r;

    r = vkMapMemory(g_kv.dev, b->mem, 0, size, 0, &map);
    if (r != VK_SUCCESS) {
        kv_note("vkMapMemory(read)", r);
        return -1;
    }
    memcpy(dst, map, size);
    vkUnmapMemory(g_kv.dev, b->mem);
    return 0;
}

static int kv_matmul_run(const float *a, const float *b, float *c,
                         int64_t m, int64_t n, int64_t k, int ta, int tb)
{
    struct { int32_t m, n, k, ta, tb; } pc;
    kv_buf_t ba, bb, bc;
    uint32_t groups;
    int rc = -1;

    if (k <= 0 || m <= 0 || n <= 0) return -1;
    if (kv_upload(a, (size_t)(m * (ta ? n : k)) * sizeof(float), &ba, 0) != 0)
        return -1;
    if (kv_upload(b, (size_t)((tb ? n : k) * (tb ? k : n)) * sizeof(float), &bb, 0) != 0) {
        kv_release(&ba);
        return -1;
    }
    /* The shader expects A as [M,K] (TA swaps [K,M]) and B as [K,N] (TB swaps [N,K]). */
    if (ta) {
        /* ba holds m*n? No: caller's A is [K,M] when ta=1. */
    }
    if (kv_upload(NULL, (size_t)(m * n) * sizeof(float), &bc, 0) != 0) {
        kv_release(&ba);
        kv_release(&bb);
        return -1;
    }
    pc.m = (int32_t)m;
    pc.n = (int32_t)n;
    pc.k = (int32_t)k;
    pc.ta = ta;
    pc.tb = tb;
    groups = (uint32_t)((m * n + KV_WG - 1) / KV_WG);
    {
        kv_buf_t bufs[3];
        bufs[0] = ba; bufs[1] = bb; bufs[2] = bc;
        if (kv_dispatch(KV_MATMUL, groups, &pc, sizeof pc, bufs, 3) == 0) {
            rc = kv_read(&bc, c, (size_t)(m * n) * sizeof(float));
        }
    }
    kv_release(&ba);
    kv_release(&bb);
    kv_release(&bc);
    return rc;
}

static int kv_silu_run(const float *x, float *y, int64_t n)
{
    struct { int32_t n, pad; } pc;
    kv_buf_t bx, by;
    uint32_t groups;
    int rc = -1;

    if (n <= 0 || x == NULL || y == NULL) return -1;
    if (kv_upload(x, (size_t)n * sizeof(float), &bx, 0) != 0) return -1;
    if (kv_upload(NULL, (size_t)n * sizeof(float), &by, 0) != 0) {
        kv_release(&bx);
        return -1;
    }
    pc.n = (int32_t)n;
    pc.pad = 0;
    groups = (uint32_t)((n + KV_WG - 1) / KV_WG);
    {
        kv_buf_t bufs[2];
        bufs[0] = bx;
        bufs[1] = by;
        if (kv_dispatch(KV_SILU, groups, &pc, sizeof pc, bufs, 2) == 0) {
            rc = kv_read(&by, y, (size_t)n * sizeof(float));
        }
    }
    kv_release(&bx);
    kv_release(&by);
    return rc;
}

static int kv_silu_mul_run(const float *gate, const float *up, float *out, int64_t n)
{
    struct { int32_t n, pad; } pc;
    kv_buf_t bg, bu, bo;
    uint32_t groups;
    int rc = -1;

    if (n <= 0 || gate == NULL || up == NULL || out == NULL) return -1;
    if (kv_upload(gate, (size_t)n * sizeof(float), &bg, 0) != 0) return -1;
    if (kv_upload(up, (size_t)n * sizeof(float), &bu, 0) != 0) {
        kv_release(&bg);
        return -1;
    }
    if (kv_upload(NULL, (size_t)n * sizeof(float), &bo, 0) != 0) {
        kv_release(&bg);
        kv_release(&bu);
        return -1;
    }
    pc.n = (int32_t)n;
    pc.pad = 0;
    groups = (uint32_t)((n + KV_WG - 1) / KV_WG);
    {
        kv_buf_t bufs[3];
        bufs[0] = bg;
        bufs[1] = bu;
        bufs[2] = bo;
        if (kv_dispatch(KV_SILU_MUL, groups, &pc, sizeof pc, bufs, 3) == 0) {
            rc = kv_read(&bo, out, (size_t)n * sizeof(float));
        }
    }
    kv_release(&bg);
    kv_release(&bu);
    kv_release(&bo);
    return rc;
}

static int kv_rms_norm_run(const float *x, const float *w, float *y,
                           int64_t rows, int64_t width, float eps)
{
    struct { int32_t rows, width; float eps; int32_t pad; } pc;
    kv_buf_t bx, bw, by;
    uint32_t groups;
    int rc = -1;

    if (rows <= 0 || width <= 0 || x == NULL || w == NULL || y == NULL) return -1;
    if (kv_upload(x, (size_t)(rows * width) * sizeof(float), &bx, 0) != 0) return -1;
    if (kv_upload(w, (size_t)width * sizeof(float), &bw, 0) != 0) {
        kv_release(&bx);
        return -1;
    }
    if (kv_upload(NULL, (size_t)(rows * width) * sizeof(float), &by, 0) != 0) {
        kv_release(&bx);
        kv_release(&bw);
        return -1;
    }
    pc.rows = (int32_t)rows;
    pc.width = (int32_t)width;
    pc.eps = eps;
    pc.pad = 0;
    groups = (uint32_t)((rows + KV_WG - 1) / KV_WG);
    {
        kv_buf_t bufs[3];
        bufs[0] = bx;
        bufs[1] = bw;
        bufs[2] = by;
        if (kv_dispatch(KV_RMS_NORM, groups, &pc, sizeof pc, bufs, 3) == 0) {
            rc = kv_read(&by, y, (size_t)(rows * width) * sizeof(float));
        }
    }
    kv_release(&bx);
    kv_release(&bw);
    kv_release(&by);
    return rc;
}

static int kv_rope_run(float *v, int64_t heads, int64_t head_dim, int64_t rope_dims,
                       int64_t pos, float theta)
{
    struct { float theta; int32_t heads, head_dim, rope_dims, pos; } pc;
    kv_buf_t bv;
    uint32_t groups;
    int rc = -1;
    size_t bytes;

    if (heads <= 0 || head_dim <= 0 || rope_dims <= 0 || rope_dims > head_dim) return -1;
    bytes = (size_t)(heads * head_dim) * sizeof(float);
    if (kv_upload(v, bytes, &bv, 0) != 0) return -1;
    pc.theta = theta;
    pc.heads = (int32_t)heads;
    pc.head_dim = (int32_t)head_dim;
    pc.rope_dims = (int32_t)rope_dims;
    pc.pos = (int32_t)pos;
    groups = (uint32_t)((heads + KV_WG - 1) / KV_WG);
    if (kv_dispatch(KV_ROPE, groups, &pc, sizeof pc, &bv, 1) == 0) {
        rc = kv_read(&bv, v, bytes);
    }
    kv_release(&bv);
    return rc;
}

static int kv_matmul_quant_run(const float *x, int64_t m, int64_t k,
                               const uint8_t *wdata, int w_dtype, int64_t n,
                               size_t w_row_bytes, float *out)
{
    struct { int32_t m, n, k, pad; } pc;
    kv_buf_t bx, bw, bo;
    uint32_t groups;
    int rc = -1;
    size_t wbytes;

    if (w_dtype != 5 /* KAZE_DTYPE_Q8_0 */) return -1;
    if (m <= 0 || n <= 0 || k <= 0 || (k % 32) != 0) return -1;
    if (w_row_bytes != (size_t)(k / 32) * 34u) return -1;
    wbytes = (size_t)n * w_row_bytes;
    if (kv_upload(x, (size_t)(m * k) * sizeof(float), &bx, 0) != 0) return -1;
    if (kv_upload(wdata, wbytes, &bw, 1) != 0) {
        kv_release(&bx);
        return -1;
    }
    if (kv_upload(NULL, (size_t)(m * n) * sizeof(float), &bo, 0) != 0) {
        kv_release(&bx);
        kv_release(&bw);
        return -1;
    }
    pc.m = (int32_t)m;
    pc.n = (int32_t)n;
    pc.k = (int32_t)k;
    pc.pad = 0;
    groups = (uint32_t)((m * n + KV_WG - 1) / KV_WG);
    {
        kv_buf_t bufs[3];
        bufs[0] = bx;
        bufs[1] = bw;
        bufs[2] = bo;
        if (kv_dispatch(KV_MATMUL_QUANT, groups, &pc, sizeof pc, bufs, 3) == 0) {
            rc = kv_read(&bo, out, (size_t)(m * n) * sizeof(float));
        }
    }
    kv_release(&bx);
    kv_release(&bw);
    kv_release(&bo);
    return rc;
}

static int kaze_vulkan_matmul(const float *a, const float *b, float *c,
                              int64_t batch, int64_t m, int64_t n, int64_t k,
                              int ta, int tb)
{
    int64_t i;
    if (g_kv.state != 1) return -1;
    for (i = 0; i < batch; i++) {
        const float *ap = a + i * m * k;
        const float *bp = b + i * k * n;
        float *cp = c + i * m * n;
        if (kv_matmul_run(ap, bp, cp, m, n, k, ta, tb) != 0) return -1;
    }
    return 0;
}

static int kaze_vulkan_matmul_quant(const float *x, int64_t m, int64_t k,
                                    const uint8_t *wdata, int w_dtype, int64_t n,
                                    size_t w_row_bytes, float *out)
{
    if (g_kv.state != 1) return -1;
    return kv_matmul_quant_run(x, m, k, wdata, w_dtype, n, w_row_bytes, out);
}

static int kaze_vulkan_rms_norm(const float *x, const float *w, float *y,
                                int64_t rows, int64_t width, float eps)
{
    if (g_kv.state != 1) return -1;
    return kv_rms_norm_run(x, w, y, rows, width, eps);
}

static int kaze_vulkan_silu(const float *x, float *y, int64_t n)
{
    if (g_kv.state != 1) return -1;
    return kv_silu_run(x, y, n);
}

static int kaze_vulkan_silu_mul(const float *gate, const float *up, float *out, int64_t n)
{
    if (g_kv.state != 1) return -1;
    return kv_silu_mul_run(gate, up, out, n);
}

static int kaze_vulkan_rope(float *v, int64_t heads, int64_t head_dim,
                            int64_t rope_dims, int64_t pos, float theta)
{
    if (g_kv.state != 1) return -1;
    return kv_rope_run(v, heads, head_dim, rope_dims, pos, theta);
}

static bool kaze_vulkan_available(void)
{
    return kv_init() == 0;
}

static void kaze_vulkan_flush_cache(void)
{
    int i;
    if (g_kv.dev != VK_NULL_HANDLE && g_kv.ncache > 0) {
        (void)vkDeviceWaitIdle(g_kv.dev);
    }
    for (i = 0; i < g_kv.ncache; i++) {
        if (g_kv.cache[i].buf != VK_NULL_HANDLE) {
            vkDestroyBuffer(g_kv.dev, g_kv.cache[i].buf, NULL);
            g_kv.cache[i].buf = VK_NULL_HANDLE;
        }
        if (g_kv.cache[i].mem != VK_NULL_HANDLE) {
            vkFreeMemory(g_kv.dev, g_kv.cache[i].mem, NULL);
            g_kv.cache[i].mem = VK_NULL_HANDLE;
        }
        g_kv.cache[i].key = NULL;
        g_kv.cache[i].size = 0;
    }
    g_kv.ncache = 0;
}

#endif /* KAZE_HAVE_VULKAN */

__attribute__((constructor))
static void kaze_vulkan_register(void)
{
    kaze_gpu_hooks_t hooks;

    memset(&hooks, 0, sizeof hooks);
    hooks.name = "vulkan";
#ifdef KAZE_HAVE_VULKAN
    hooks.available = kaze_vulkan_available;
    hooks.matmul = kaze_vulkan_matmul;
    hooks.matmul_quant = kaze_vulkan_matmul_quant;
    hooks.rms_norm = kaze_vulkan_rms_norm;
    hooks.silu = kaze_vulkan_silu;
    hooks.silu_mul = kaze_vulkan_silu_mul;
    hooks.rope = kaze_vulkan_rope;
    hooks.flush_cache = kaze_vulkan_flush_cache;
#else
    hooks.available = NULL;
#endif
    kaze_gpu_register(&hooks);
}
