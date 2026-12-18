// SPDX-License-Identifier: GPL-3.0-only
// Bring-Your-Own-File (BYOF) HelixSR Model E runtime for ViceFX F4.
// Loads user-supplied HXPS5B01 bundles from /data/helixsr/model-e-<lw>x<lh>-<ow>x<oh>.hxbin.
// Zero model weights or SPIR-V shaders are embedded in this source or the compiled ELF.
#include "hx_bundle.h"

#define HX_BYOF_DIR "/data/helixsr"
#define HX_BYOF_FLAG "/data/ps5-fg-upscaler-helixsr"
#define HX_BYOF_PAIRS 4

struct HxByofPair
{
    const char *name;
    const char *what;
    uint32_t lw, lh, ow, oh;
    bool present;
    uint32_t vram_bytes;
    uint32_t n_pipes;
};

static HxByofPair g_hx_pairs[HX_BYOF_PAIRS] = {
    {"HX_1440q", "1080p -> 1440p (BYOF)", 1920, 1080, 2560, 1440, false, 0, 0},
    {"HX_1440p", "720p -> 1440p (BYOF)", 1280, 720, 2560, 1440, false, 0, 0},
    {"HX_4k1080", "1080p -> 4K (BYOF)", 1920, 1080, 3840, 2160, false, 0, 0},
    {"HX_4k720", "720p -> 4K (BYOF)", 1280, 720, 3840, 2160, false, 0, 0},
};

static struct
{
    /* Temporary CPU file buffer kept only while compiling pipelines & uploading weights */
    uint8_t *file_buf;
    size_t file_bytes;
    HxBundleView view;
    bool loaded;
    /* Runtime metadata copied out of file_buf so file_buf can be freed once READY */
    uint32_t n_buffers;
    uint32_t buf_ids[HX_MAX_BUFFERS];
    uint32_t n_images;
    uint32_t img_ids[HX_MAX_IMAGES];
    uint32_t n_dispatches;
    HxBinDispatch dispatches[HX_MAX_DISPATCHES];
    HxBinPlan plans[HX_MAX_PLANS];
    alignas(16) uint8_t templates[HX_MAX_PLANS][HX_UBO_BYTES];
    /* GPU resources owned by the active HelixSR chain */
    VkBuffer buffers[HX_MAX_RES_ID];
    VmaAllocation ba[HX_MAX_RES_ID];
    VkImage images[HX_MAX_RES_ID];
    VmaAllocation ia[HX_MAX_RES_ID];
    VkImageView views[HX_MAX_RES_ID];
    VkSampler nearest;
    VkDescriptorSet sets[F4_RING][HX_MAX_PASSES_PER_FRAME];
    VkDescriptorSet initial[HX_MAX_PASSES_PER_FRAME];
    uint64_t origin;
    char last_err[128];
} hx_live;

static bool hx_read_exact(int fd, void *dst, size_t n)
{
    uint8_t *p = static_cast<uint8_t *>(dst);
    while (n > 0)
    {
        const ssize_t r = read(fd, p, n);
        if (r <= 0)
            return false;
        p += r;
        n -= (size_t)r;
    }
    return true;
}

/* Probe /data/helixsr/ for valid HXPS5B01 headers at module startup (reads 88 B per file). */
static void hx_byof_probe(void)
{
    int found = 0;
    for (int i = 0; i < HX_BYOF_PAIRS; i++)
    {
        HxByofPair &P = g_hx_pairs[i];
        P.present = false;
        P.vram_bytes = 0;
        P.n_pipes = 0;
        char path[160];
        hx_bundle_path(path, sizeof(path), HX_BYOF_DIR, P.lw, P.lh, P.ow, P.oh);
        const int fd = open(path, O_RDONLY);
        if (fd < 0)
            continue;
        struct stat st = {};
        HxBundleHeader hdr = {};
        char err[96] = {};
        size_t expected = 0;
        const bool ok = fstat(fd, &st) == 0 && st.st_size >= (off_t)sizeof(hdr) &&
                        hx_read_exact(fd, &hdr, sizeof(hdr)) &&
                        hx_bundle_check_header(hdr, &expected, err, sizeof(err)) &&
                        (size_t)st.st_size == expected &&
                        hdr.lw == P.lw && hdr.lh == P.lh && hdr.ow == P.ow && hdr.oh == P.oh;
        close(fd);
        if (ok)
        {
            P.present = true;
            P.vram_bytes = hdr.vram_bytes;
            P.n_pipes = hdr.n_pipes;
            found++;
            F4L("HelixSR BYOF: found %s (%u pipelines, ~%.1f MiB VRAM, %.2f MiB file)\n", path, hdr.n_pipes,
                (double)hdr.vram_bytes / 1048576.0, (double)st.st_size / 1048576.0);
        }
        else
        {
            F4L("HelixSR BYOF: skipped %s (%s)\n", path, err[0] ? err : "size/dimension mismatch");
        }
    }
    if (found == 0)
        F4L("HelixSR BYOF: no .hxbin bundles found in %s (drop model-e-1920x1080-2560x1440.hxbin there)\n",
            HX_BYOF_DIR);
}

static bool hx_byof_any_present(void)
{
    for (int i = 0; i < HX_BYOF_PAIRS; i++)
        if (g_hx_pairs[i].present)
            return true;
    return false;
}

static const char *hx_byof_pairs_help(void)
{
    static char text[160];
    if (!hx_byof_any_present())
    {
        snprintf(text, sizeof(text), "Put model-e-<in>-<out>.hxbin in %s/.", HX_BYOF_DIR);
        return text;
    }
    int n = snprintf(text, sizeof(text), "HELIXSR E (BYOF):");
    bool first = true;
    for (int i = 0; i < HX_BYOF_PAIRS && n < (int)sizeof(text) - 32; i++)
    {
        if (!g_hx_pairs[i].present)
            continue;
        n += snprintf(text + n, sizeof(text) - (size_t)n, "%s %up->%up", first ? "" : ",", g_hx_pairs[i].lh,
                      g_hx_pairs[i].oh);
        first = false;
    }
    snprintf(text + n, sizeof(text) - (size_t)n, ".");
    return text;
}

static void hx_byof_free_file(void)
{
    if (hx_live.file_buf)
        free(hx_live.file_buf);
    hx_live.file_buf = nullptr;
    hx_live.file_bytes = 0;
    hx_live.loaded = false;
    memset(&hx_live.view, 0, sizeof(hx_live.view));
}

static void hx_byof_release(void)
{
    hx_byof_free_file();
    for (uint32_t i = 0; i < hx_live.n_buffers; i++)
    {
        const uint32_t id = hx_live.buf_ids[i];
        if (id < HX_MAX_RES_ID && hx_live.buffers[id])
            vmaDestroyBuffer(g_f4.va, hx_live.buffers[id], hx_live.ba[id]);
    }
    for (uint32_t i = 0; i < hx_live.n_images; i++)
    {
        const uint32_t id = hx_live.img_ids[i];
        if (id < HX_MAX_RES_ID)
        {
            if (hx_live.views[id])
                vkDestroyImageView(g_f4.dev, hx_live.views[id], nullptr);
            if (hx_live.images[id])
                vmaDestroyImage(g_f4.va, hx_live.images[id], hx_live.ia[id]);
        }
    }
    if (hx_live.nearest)
        vkDestroySampler(g_f4.dev, hx_live.nearest, nullptr);
    memset(&hx_live, 0, sizeof(hx_live));
}

static bool hx_byof_load_file(uint32_t lw, uint32_t lh, uint32_t ow, uint32_t oh)
{
    hx_byof_free_file();
    char path[160];
    hx_bundle_path(path, sizeof(path), HX_BYOF_DIR, lw, lh, ow, oh);
    const int fd = open(path, O_RDONLY);
    if (fd < 0)
    {
        snprintf(hx_live.last_err, sizeof(hx_live.last_err), "missing %s", path);
        return false;
    }
    struct stat st = {};
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(HxBundleHeader) ||
        st.st_size > (off_t)HX_MAX_FILE_BYTES)
    {
        close(fd);
        snprintf(hx_live.last_err, sizeof(hx_live.last_err), "invalid file size for %s", path);
        return false;
    }
    const size_t bytes = (size_t)st.st_size;
    uint8_t *buf = static_cast<uint8_t *>(malloc(bytes));
    if (!buf)
    {
        close(fd);
        snprintf(hx_live.last_err, sizeof(hx_live.last_err), "out of host memory reading %s", path);
        return false;
    }
    const bool got = hx_read_exact(fd, buf, bytes);
    close(fd);
    if (!got)
    {
        free(buf);
        snprintf(hx_live.last_err, sizeof(hx_live.last_err), "short read on %s", path);
        return false;
    }
    HxBundleView v = {};
    if (!hx_bundle_parse(buf, bytes, &v, hx_live.last_err, sizeof(hx_live.last_err)))
    {
        free(buf);
        return false;
    }
    if (v.hdr.lw != lw || v.hdr.lh != lh || v.hdr.ow != ow || v.hdr.oh != oh)
    {
        free(buf);
        snprintf(hx_live.last_err, sizeof(hx_live.last_err), "bundle dimensions mismatch");
        return false;
    }
    hx_live.file_buf = buf;
    hx_live.file_bytes = bytes;
    hx_live.view = v;
    hx_live.loaded = true;
    F4L("HelixSR BYOF: loaded & verified %s (%u pipelines, %u buffers, %u images, %u dispatches)\n", path,
        v.hdr.n_pipes, v.hdr.n_buffers, v.hdr.n_images, v.hdr.n_dispatches);
    return true;
}

static bool hx_byof_resources(void)
{
    if (!hx_live.loaded)
        return false;
    const HxBundleView &v = hx_live.view;
    VkSamplerCreateInfo sc = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sc.addressModeU = sc.addressModeV = sc.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(g_f4.dev, &sc, nullptr, &hx_live.nearest) != VK_SUCCESS)
        return false;

    hx_live.n_buffers = v.hdr.n_buffers;
    for (uint32_t i = 0; i < v.hdr.n_buffers; i++)
    {
        const HxBinBuffer &b = v.buffers[i];
        hx_live.buf_ids[i] = b.id;
        void *ptr = nullptr;
        if (!f4_buffer(b.size, b.usage, &hx_live.buffers[b.id], &hx_live.ba[b.id], &ptr, "HelixSR buffer"))
            return false;
        if (b.data_off != HX_NO_DATA)
            memcpy(ptr, v.blob + b.data_off, b.size);
        else
            memset(ptr, 0, b.size);
        ps5vk_flush_cpu_cache(ptr, b.size);
    }

    hx_live.n_images = v.hdr.n_images;
    for (uint32_t i = 0; i < v.hdr.n_images; i++)
    {
        const HxBinImage &im = v.images[i];
        hx_live.img_ids[i] = im.id;
        if (!f4_image(im.w, im.h, VkFormat(im.fmt), true, true, &hx_live.images[im.id], &hx_live.ia[im.id],
                      &hx_live.views[im.id], "HelixSR history"))
            return false;
        void *ptr = nullptr;
        if (vmaMapMemory(g_f4.va, hx_live.ia[im.id], &ptr) != VK_SUCCESS)
            return false;
        VkMemoryRequirements req = {};
        vkGetImageMemoryRequirements(g_f4.dev, hx_live.images[im.id], &req);
        memset(ptr, 0, req.size);
        ps5vk_flush_cpu_cache(ptr, req.size);
        vmaUnmapMemory(g_f4.va, hx_live.ia[im.id]);
    }

    for (uint32_t i = 0; i < F4_RING; i++)
    {
        if (!f4_buffer(HX_UBO_BYTES, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &g_f4.ubo[i], &g_f4.ubo_a[i], &g_f4.ubo_map[i],
                       "HelixSR constants"))
            return false;
        memset(g_f4.ubo_map[i], 0, HX_UBO_BYTES);
        ps5vk_flush_cpu_cache(g_f4.ubo_map[i], HX_UBO_BYTES);
    }

    /* Copy lightweight execution tables so the multi-MB file_buf can be freed after descriptors are built */
    hx_live.n_dispatches = v.hdr.n_dispatches;
    memcpy(hx_live.dispatches, v.dispatches, (size_t)v.hdr.n_dispatches * sizeof(HxBinDispatch));
    memcpy(hx_live.plans, v.plans, (size_t)HX_MAX_PLANS * sizeof(HxBinPlan));
    for (uint32_t f = 0; f < HX_MAX_PLANS; f++)
        memcpy(hx_live.templates[f], v.blob + v.plans[f].args_off, HX_UBO_BYTES);

    hx_live.origin = __atomic_load_n(&g_f4_use, __ATOMIC_ACQUIRE);
    return true;
}

static bool hx_byof_descriptors(uint32_t slot, uint32_t phase, VkDescriptorSet *sets)
{
    if (!hx_live.loaded)
        return false;
    const HxBundleView &v = hx_live.view;
    const HxBinPlan &p = hx_live.plans[phase];
    for (uint32_t j = 0; j < p.count; j++)
    {
        const HxBinDispatch &job = hx_live.dispatches[p.start + j];
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = g_f4.dpool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &g_f4.dsl[job.pipeline];
        if (vkAllocateDescriptorSets(g_f4.dev, &ai, sets + j) != VK_SUCCESS)
            return false;
        for (uint32_t h = 0; h < job.desc_count; h++)
        {
            const HxBinDescriptor &d = v.descriptors[job.desc_first + h];
            VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = sets[j];
            w.dstBinding = d.slot;
            w.dstArrayElement = d.element;
            w.descriptorType = VkDescriptorType(d.type);
            w.descriptorCount = 1;
            VkDescriptorBufferInfo bi = {};
            VkDescriptorImageInfo ii = {};
            if (d.type == 6u || d.type == 7u)
            {
                bi.buffer = d.resource == 1u ? g_f4.ubo[slot] : hx_live.buffers[d.resource];
                if (!bi.buffer)
                    return false;
                bi.offset = d.offset;
                bi.range = d.bytes;
                w.pBufferInfo = &bi;
            }
            else
            {
                ii.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                if (d.type == 0u)
                    ii.sampler = d.resource ? g_f4.samp : hx_live.nearest;
                else
                {
                    ii.imageView = d.resource >= HX_MAX_RES_ID ? g_f4.dview[d.resource - HX_MAX_RES_ID]
                                                               : hx_live.views[d.resource];
                    if (!ii.imageView)
                        return false;
                }
                w.pImageInfo = &ii;
            }
            vkUpdateDescriptorSets(g_f4.dev, 1, &w, 0, nullptr);
        }
    }
    return true;
}

static void hx_byof_patch_ubo(uint8_t *u, uint32_t phase, float jx, float jy, float px, float py, bool reset)
{
    const HxBinPlan &plan = hx_live.plans[phase];
    memcpy(u, hx_live.templates[phase], HX_UBO_BYTES);
    if (plan.x)
        memcpy(u + plan.x, &jx, 4);
    if (plan.y)
        memcpy(u + plan.y, &jy, 4);
    if (plan.x2)
        memcpy(u + plan.x2, &jx, 4);
    if (plan.y2)
        memcpy(u + plan.y2, &jy, 4);
    if (plan.prevX && plan.prevY)
    {
        memcpy(u + plan.prevX, &px, 4);
        memcpy(u + plan.prevY, &py, 4);
    }
    if (plan.reset)
    {
        const uint32_t rval = reset ? 1u : 0u;
        memcpy(u + plan.reset, &rval, 4);
    }
    ps5vk_flush_cpu_cache(u, HX_UBO_BYTES);
}

static int hx_byof_record_slot(VkCommandBuffer cmd, uint64_t seq, f4_slot &s)
{
    const uint32_t i = (uint32_t)(seq % F4_RING);
    const uint64_t n = seq - hx_live.origin;
    s.hx_phase = n == 0 ? 0u : (n & 1u) ? 1u : 2u;
    const HxBinPlan &p = hx_live.plans[s.hx_phase];
    const VkDescriptorSet *sets = n ? hx_live.sets[i] : hx_live.initial;
    for (uint32_t j = 0; j < p.count; j++)
    {
        const HxBinDispatch &job = hx_live.dispatches[p.start + j];
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_f4.pipe[job.pipeline]);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_f4.pl[job.pipeline], 0, 1, &sets[j], 0,
                                nullptr);
        vkCmdDispatch(cmd, job.x, job.y, job.z);
    }
    return (int)p.count;
}
