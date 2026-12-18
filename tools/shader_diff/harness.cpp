// Differential shader test harness (host, SwiftShader or any Vulkan ICD).
// Translates one ps_3_0 .bin with shims/sm3_spirv.cpp, runs it for N test vectors on a 1x1 target
// and prints the 4 colour outputs per vector.  A generated passthrough vs_3_0 (also translated by
// sm3_spirv) feeds the pixel-shader inputs from VS constants, so interpolants are exactly the
// given values.  All samplers return a constant colour (1x1 textures).
//
// usage: harness <ps.bin> <vectors.bin> <nvec> <out.txt>
//   vectors.bin per vector: float f[256*4], uint32 b[16*4], int32 i[16*4], float in[16*4]
#include "sm3_spirv.h"

#include <vulkan/vulkan.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <vector>

#define VK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { std::fprintf(stderr, "%s failed %d (line %d)\n", #x, r_, __LINE__); std::exit(3); } } while (0)

static std::vector<uint32_t> read_words(const char* path) {
    std::vector<uint32_t> w;
    FILE* f = std::fopen(path, "rb");
    if (!f) { std::perror(path); std::exit(2); }
    uint32_t x;
    while (std::fread(&x, 4, 1, f) == 1) w.push_back(x);
    std::fclose(f);
    return w;
}

static uint32_t find_mem(VkPhysicalDevice pd, uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    std::fprintf(stderr, "no memory type\n");
    std::exit(3);
}

struct Buf { VkBuffer b; VkDeviceMemory m; void* p; };
static VkDevice dev;
static VkPhysicalDevice pdev;

static Buf make_buf(size_t size, VkBufferUsageFlags usage) {
    Buf r{};
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size; bi.usage = usage;
    VK(vkCreateBuffer(dev, &bi, nullptr, &r.b));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, r.b, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = find_mem(pdev, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK(vkAllocateMemory(dev, &ai, nullptr, &r.m));
    VK(vkBindBufferMemory(dev, r.b, r.m, 0));
    VK(vkMapMemory(dev, r.m, 0, size, 0, &r.p));
    return r;
}

// ---- passthrough vs_3_0 bytecode -------------------------------------------------------------
static uint32_t dst_tok(uint32_t type, uint32_t num, uint32_t mask = 0xF) {
    return 0x80000000u | ((type & 7) << 28) | ((type & 0x18) << 8) | (mask << 16) | num;
}
static uint32_t src_tok(uint32_t type, uint32_t num) {
    return 0x80000000u | ((type & 7) << 28) | ((type & 0x18) << 8) | (0xE4u << 16) | num;
}
static std::vector<uint32_t> make_vs(const std::vector<sm3::IoDecl>& ps_inputs) {
    std::vector<uint32_t> t;
    t.push_back(0xFFFE0300u);
    auto dcl = [&](uint32_t usage, uint32_t idx, uint32_t dt) {
        t.push_back(31u | (2u << 24));
        t.push_back(0x80000000u | usage | (idx << 16));
        t.push_back(dst_tok(dt >> 8 ? 0 : dt, 0)); // placeholder, replaced below
    };
    (void)dcl;
    // dcl_position v0
    t.push_back(31u | (2u << 24)); t.push_back(0x80000000u | 0u); t.push_back(dst_tok(1, 0));
    // dcl_position o0
    t.push_back(31u | (2u << 24)); t.push_back(0x80000000u | 0u); t.push_back(dst_tok(6, 0));
    std::set<uint32_t> seen;
    uint32_t onum = 1;
    std::vector<std::pair<uint32_t, uint32_t>> movs;  // o reg, const reg (= io location)
    for (const auto& in : ps_inputs) {
        const uint32_t loc = sm3::io_location(in.usage, in.index);
        if (!seen.insert(loc).second) continue;
        t.push_back(31u | (2u << 24)); t.push_back(0x80000000u | in.usage | (in.index << 16)); t.push_back(dst_tok(6, onum));
        movs.push_back({onum, loc});
        ++onum;
    }
    // mov o0, v0
    t.push_back(1u | (2u << 24)); t.push_back(dst_tok(6, 0)); t.push_back(src_tok(1, 0));
    for (auto& m : movs) {
        t.push_back(1u | (2u << 24)); t.push_back(dst_tok(6, m.first)); t.push_back(src_tok(2, m.second));
    }
    t.push_back(0x0000FFFFu);
    return t;
}

int main(int argc, char** argv) {
    if (argc < 5) { std::fprintf(stderr, "usage: harness ps.bin vectors.bin nvec out.txt\n"); return 2; }
    const bool probe = std::strcmp(argv[1], "PROBE") == 0;
    std::vector<uint32_t> psw;
    if (probe) {  // ps_3_0: dcl_texcoord2 v0.xy ; mov oC0, v0
        psw = {0xFFFF0300u, 31u | (2u << 24), 0x80000000u | 5u | (2u << 16), dst_tok(1, 0, 3),
               1u | (2u << 24), dst_tok(8, 0), src_tok(1, 0), 0x0000FFFFu};
    } else {
        psw = read_words(argv[1]);
    }
    const int nvec = std::atoi(argv[3]);
    sm3::Result ps;
    sm3::translate(psw.data(), psw.size(), ps);
    if (!ps.ok) { std::printf("TRANSLATE_FAIL %s\n", ps.error.c_str()); return 4; }
    if (ps.uses_vpos || ps.uses_vface) { std::printf("SKIP vpos/vface\n"); return 5; }
    const std::vector<uint32_t> vsw = std::getenv("VSFILE") ? read_words(std::getenv("VSFILE")) : make_vs(ps.outputs);
    sm3::Result vs;
    sm3::translate(vsw.data(), vsw.size(), vs);
    if (!vs.ok) { std::printf("VS_TRANSLATE_FAIL %s\n", vs.error.c_str()); return 4; }

    FILE* vf = std::fopen(argv[2], "rb");
    const size_t vec_bytes = (256 * 4 + 64 + 64 + 64) * 4;
    std::vector<uint8_t> vecs(vec_bytes * nvec);
    if (std::fread(vecs.data(), 1, vecs.size(), vf) != vecs.size()) { std::fprintf(stderr, "short vectors\n"); return 2; }
    std::fclose(vf);

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_0;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkInstance inst;
    VK(vkCreateInstance(&ici, nullptr, &inst));
    uint32_t n = 1;
    VK(vkEnumeratePhysicalDevices(inst, &n, &pdev));
    float prio = 1;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = 0; qi.queueCount = 1; qi.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qi;
    VK(vkCreateDevice(pdev, &dci, nullptr, &dev));
    VkQueue q;
    vkGetDeviceQueue(dev, 0, 0, &q);

    auto mkmod = [&](const std::vector<uint32_t>& w) {
        VkShaderModuleCreateInfo si{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        si.codeSize = w.size() * 4; si.pCode = w.data();
        VkShaderModule m;
        VK(vkCreateShaderModule(dev, &si, nullptr, &m));
        return m;
    };
    VkShaderModule vsm = mkmod(vs.spirv), psm = mkmod(ps.spirv);

    // descriptor layout
    std::vector<VkDescriptorSetLayoutBinding> lb;
    lb.push_back({0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr});
    lb.push_back({1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr});
    for (uint32_t s = 0; s < 16; ++s) lb.push_back({2 + s, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr});
    VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dli.bindingCount = static_cast<uint32_t>(lb.size()); dli.pBindings = lb.data();
    VkDescriptorSetLayout dsl;
    VK(vkCreateDescriptorSetLayout(dev, &dli, nullptr, &dsl));
    VkPushConstantRange pcr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1; pli.pSetLayouts = &dsl; pli.pushConstantRangeCount = 1; pli.pPushConstantRanges = &pcr;
    VkPipelineLayout pl;
    VK(vkCreatePipelineLayout(dev, &pli, nullptr, &pl));

    // render pass: 4 x RGBA32F
    VkAttachmentDescription ad[4];
    VkAttachmentReference ar[4];
    for (int i = 0; i < 4; ++i) {
        ad[i] = {};
        ad[i].format = VK_FORMAT_R32G32B32A32_SFLOAT; ad[i].samples = VK_SAMPLE_COUNT_1_BIT;
        ad[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; ad[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ad[i].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; ad[i].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        ad[i].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; ad[i].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        ar[i] = {static_cast<uint32_t>(i), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    }
    VkSubpassDescription sp{};
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sp.colorAttachmentCount = 4; sp.pColorAttachments = ar;
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = 4; rpi.pAttachments = ad; rpi.subpassCount = 1; rpi.pSubpasses = &sp;
    VkRenderPass rp;
    VK(vkCreateRenderPass(dev, &rpi, nullptr, &rp));

    // pipeline
    VkPipelineShaderStageCreateInfo st[2]{};
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vsm; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = psm; st[1].pName = "main";
    VkVertexInputBindingDescription vb{0, std::getenv("VTXFILE") ? 32u : 16u, VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription va[2] = {{0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0}, {1, 0, VK_FORMAT_R32G32_SFLOAT, 16}};
    VkPipelineVertexInputStateCreateInfo vis{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vis.vertexBindingDescriptionCount = 1; vis.pVertexBindingDescriptions = &vb;
    vis.vertexAttributeDescriptionCount = std::getenv("VTXFILE") ? 2u : 1u; vis.pVertexAttributeDescriptions = va;
    VkPipelineInputAssemblyStateCreateInfo ias{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ias.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    const uint32_t RT_W2 = std::getenv("RTW") ? std::atoi(std::getenv("RTW")) : 1, RT_H2 = std::getenv("RTH") ? std::atoi(std::getenv("RTH")) : 1;
    VkViewport vp{0, 0, static_cast<float>(RT_W2), static_cast<float>(RT_H2), 0, 1};
    VkRect2D sc{{0, 0}, {RT_W2, RT_H2}};
    VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vps.viewportCount = 1; vps.pViewports = &vp; vps.scissorCount = 1; vps.pScissors = &sc;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba[4]{};
    for (auto& c : cba) c.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cbs.attachmentCount = 4; cbs.pAttachments = cba;
    VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gp.stageCount = 2; gp.pStages = st; gp.pVertexInputState = &vis; gp.pInputAssemblyState = &ias;
    gp.pViewportState = &vps; gp.pRasterizationState = &rs; gp.pMultisampleState = &ms; gp.pColorBlendState = &cbs;
    gp.layout = pl; gp.renderPass = rp;
    VkPipeline pipe;
    VK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, nullptr, &pipe));

    // targets
    VkImage timg[4]; VkDeviceMemory tmem[4]; VkImageView tview[4];
    for (int i = 0; i < 4; ++i) {
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D; ii.format = VK_FORMAT_R32G32B32A32_SFLOAT; ii.extent = {RT_W2, RT_H2, 1};
        ii.mipLevels = 1; ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK(vkCreateImage(dev, &ii, nullptr, &timg[i]));
        VkMemoryRequirements mr; vkGetImageMemoryRequirements(dev, timg[i], &mr);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = mr.size; ai.memoryTypeIndex = find_mem(pdev, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK(vkAllocateMemory(dev, &ai, nullptr, &tmem[i]));
        VK(vkBindImageMemory(dev, timg[i], tmem[i], 0));
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = timg[i]; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = VK_FORMAT_R32G32B32A32_SFLOAT;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VK(vkCreateImageView(dev, &vi, nullptr, &tview[i]));
    }
    VkImageView atts[4] = {tview[0], tview[1], tview[2], tview[3]};
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = rp; fi.attachmentCount = 4; fi.pAttachments = atts; fi.width = RT_W2; fi.height = RT_H2; fi.layers = 1;
    VkFramebuffer fb;
    VK(vkCreateFramebuffer(dev, &fi, nullptr, &fb));

    // constant-colour sampler textures: 2D and cube (1x1, RGBA32F, uploaded through a staging buffer)
    Buf stage = make_buf(70000, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    Buf ubo_vs = make_buf(4608, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
    Buf ubo_ps = make_buf(4608, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
    Buf vbuf = make_buf(48, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    const float verts[12] = {-1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1};
    std::memcpy(vbuf.p, verts, sizeof verts);
    const char* vtxfile = std::getenv("VTXFILE");
    const char* vscfile = std::getenv("VSCFILE");
    const uint32_t RT_W = std::getenv("RTW") ? std::atoi(std::getenv("RTW")) : 1;
    const uint32_t RT_H = std::getenv("RTH") ? std::atoi(std::getenv("RTH")) : 1;
    Buf vbuf2 = make_buf(4096, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
    if (vtxfile) {
        FILE* vf2 = std::fopen(vtxfile, "rb");
        const size_t n2 = std::fread(vbuf2.p, 1, 1024, vf2);
        (void)n2;
        std::fclose(vf2);
        const uint16_t idx[6] = {0, 1, 2, 2, 1, 3};
        std::memcpy(static_cast<uint8_t*>(vbuf2.p) + 2048, idx, sizeof idx);
    }

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR; sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VkSampler smp;
    VK(vkCreateSampler(dev, &sci, nullptr, &smp));

    struct Tex { VkImage img; VkImageView view; };
    auto make_tex = [&](bool cube) {
        Tex t{};
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
        ii.imageType = VK_IMAGE_TYPE_2D; ii.format = VK_FORMAT_R32G32B32A32_SFLOAT; ii.extent = {cube ? 1u : 64u, cube ? 1u : 64u, 1};
        ii.mipLevels = 1; ii.arrayLayers = cube ? 6 : 1; ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK(vkCreateImage(dev, &ii, nullptr, &t.img));
        VkMemoryRequirements mr; vkGetImageMemoryRequirements(dev, t.img, &mr);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = mr.size; ai.memoryTypeIndex = find_mem(pdev, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VkDeviceMemory mem;
        VK(vkAllocateMemory(dev, &ai, nullptr, &mem));
        VK(vkBindImageMemory(dev, t.img, mem, 0));
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = t.img; vi.viewType = cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D; vi.format = VK_FORMAT_R32G32B32A32_SFLOAT;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, cube ? 6u : 1u};
        VK(vkCreateImageView(dev, &vi, nullptr, &t.view));
        return t;
    };
    Tex tex2d = make_tex(false), texcube = make_tex(true);

    VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool pool;
    VK(vkCreateCommandPool(dev, &cpi, nullptr, &pool));
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = pool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount = 1;
    VkCommandBuffer cb;
    VK(vkAllocateCommandBuffers(dev, &cai, &cb));
    auto submit_wait = [&]() {
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1; si.pCommandBuffers = &cb;
        VK(vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE));
        VK(vkQueueWaitIdle(q));
    };
    auto begin = [&]() {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK(vkResetCommandBuffer(cb, 0));
        VK(vkBeginCommandBuffer(cb, &bi));
    };

    // sampler constants: texel colour for sampler s = same on python side
    // upload: sample colour is (0.20+0.05*s, 0.50, 0.30+0.03*s, 0.70) -- but one colour is used for
    // all samplers since only one image is bound; s is encoded by using separate images per sampler.
    std::vector<Tex> t2(16), tc(16);
    for (int s = 0; s < 16; ++s) { t2[s] = make_tex(false); tc[s] = make_tex(true); }
    for (int pass = 0; pass < 2; ++pass) {
        for (int s = 0; s < 16; ++s) {
            Tex& t = pass ? tc[s] : t2[s];
            const uint32_t layers = pass ? 6 : 1;
            float col[4] = {0.20f + 0.05f * s, 0.50f, 0.30f + 0.03f * s, 0.70f};
            if (pass == 0) {  // 2D: gradient texture R=u G=v B=0.1*s A=1 (texel centres)
                float* g = static_cast<float*>(stage.p);
                for (int y = 0; y < 64; ++y) for (int x = 0; x < 64; ++x) {
                    g[(y * 64 + x) * 4 + 0] = (x + 0.5f) / 64.0f; g[(y * 64 + x) * 4 + 1] = (y + 0.5f) / 64.0f;
                    g[(y * 64 + x) * 4 + 2] = 0.1f * s; g[(y * 64 + x) * 4 + 3] = 1.0f;
                }
            } else {
                std::memcpy(stage.p, col, 16);
            }
            begin();
            VkImageMemoryBarrier b0{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b0.image = t.img; b0.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b0.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b0.srcQueueFamilyIndex = b0.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b0.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b0);
            for (uint32_t l = 0; l < layers; ++l) {
                VkBufferImageCopy bc{};
                bc.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, l, 1};
                bc.imageExtent = {pass == 0 ? 64u : 1u, pass == 0 ? 64u : 1u, 1};
                vkCmdCopyBufferToImage(cb, stage.b, t.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
            }
            VkImageMemoryBarrier b1 = b0;
            b1.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b1.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            b1.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b1.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b1);
            VK(vkEndCommandBuffer(cb));
            submit_wait();
        }
    }

    VkDescriptorPoolSize dps[2] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 16}};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = 1; dpi.poolSizeCount = 2; dpi.pPoolSizes = dps;
    VkDescriptorPool dp;
    VK(vkCreateDescriptorPool(dev, &dpi, nullptr, &dp));
    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool = dp; dai.descriptorSetCount = 1; dai.pSetLayouts = &dsl;
    VkDescriptorSet ds;
    VK(vkAllocateDescriptorSets(dev, &dai, &ds));
    std::vector<VkWriteDescriptorSet> wr;
    VkDescriptorBufferInfo bi0{ubo_vs.b, 0, 4608}, bi1{ubo_ps.b, 0, 4608};
    VkDescriptorImageInfo ii[16];
    std::vector<bool> is_cube(16, false);
    for (const auto& sd : ps.samplers) if (sd.reg < 16) is_cube[sd.reg] = (sd.dim == 3);
    for (int s = 0; s < 16; ++s) {
        ii[s] = {smp, is_cube[s] ? tc[s].view : t2[s].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    }
    auto wbuf = [&](uint32_t b, VkDescriptorBufferInfo* bi) {
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = ds; w.dstBinding = b; w.descriptorCount = 1; w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; w.pBufferInfo = bi;
        wr.push_back(w);
    };
    wbuf(0, &bi0); wbuf(1, &bi1);
    for (uint32_t s = 0; s < 16; ++s) {
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = ds; w.dstBinding = 2 + s; w.descriptorCount = 1; w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w.pImageInfo = &ii[s];
        wr.push_back(w);
    }
    vkUpdateDescriptorSets(dev, static_cast<uint32_t>(wr.size()), wr.data(), 0, nullptr);

    Buf readback = make_buf(1 << 20, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    FILE* out = std::fopen(argv[4], "w");
    for (int v = 0; v < nvec; ++v) {
        const uint8_t* base = vecs.data() + static_cast<size_t>(v) * vec_bytes;
        const float* fconst = reinterpret_cast<const float*>(base);
        const uint8_t* bi_ = base + 256 * 16;      // b[16] uvec4
        const uint8_t* ii_ = base + 256 * 16 + 256; // i[16] ivec4
        const float* inputs = reinterpret_cast<const float*>(base + 256 * 16 + 512);
        // PS block: constants as given
        std::memcpy(ubo_ps.p, fconst, 256 * 16);
        std::memcpy(static_cast<uint8_t*>(ubo_ps.p) + 256 * 16, bi_, 256);
        std::memcpy(static_cast<uint8_t*>(ubo_ps.p) + 256 * 16 + 256, ii_, 256);
        // VS block: c[loc] = input value for that interpolant
        std::memset(ubo_vs.p, 0, 4608);
        std::memcpy(ubo_vs.p, inputs, 16 * 16);
        if (vscfile) { FILE* cf = std::fopen(vscfile, "rb"); const size_t nn = std::fread(ubo_vs.p, 1, 4096, cf); (void)nn; std::fclose(cf); }
        begin();
        VkClearValue cv[4];
        for (auto& c : cv) { c.color.float32[0] = c.color.float32[1] = c.color.float32[2] = c.color.float32[3] = -777.0f; }
        VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rbi.renderPass = rp; rbi.framebuffer = fb; rbi.renderArea = {{0, 0}, {RT_W2, RT_H2}}; rbi.clearValueCount = 4; rbi.pClearValues = cv;
        vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &ds, 0, nullptr);
        const float pc[4] = {0, 0, 0, 0};
        vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, pc);
        VkDeviceSize off = 0;
        if (vtxfile) {
            vkCmdBindVertexBuffers(cb, 0, 1, &vbuf2.b, &off);
            vkCmdBindIndexBuffer(cb, vbuf2.b, 2048, VK_INDEX_TYPE_UINT16);
            vkCmdDrawIndexed(cb, 6, 1, 0, 0, 0);
        } else {
            vkCmdBindVertexBuffers(cb, 0, 1, &vbuf.b, &off);
            vkCmdDraw(cb, 3, 1, 0, 0);
        }
        vkCmdEndRenderPass(cb);
        for (int i = 0; i < 4; ++i) {
            if (i > 0 && (RT_W2 > 1 || RT_H2 > 1)) continue;
            VkBufferImageCopy bc{};
            bc.bufferOffset = i * 16;
            bc.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bc.imageExtent = {1, 1, 1};
            if (i == 0 && (RT_W2 > 1 || RT_H2 > 1)) bc.imageExtent = {RT_W2, RT_H2, 1};
            vkCmdCopyImageToBuffer(cb, timg[i], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.b, 1, &bc);
        }
        VK(vkEndCommandBuffer(cb));
        submit_wait();
        const float* r = static_cast<const float*>(readback.p);
        if (RT_W2 > 1 || RT_H2 > 1) { for (uint32_t i = 0; i < RT_W2 * RT_H2 * 4; ++i) std::fprintf(out, "%.6g ", r[i]); std::fprintf(out, "\n"); continue; }
        for (int i = 0; i < 16; ++i) std::fprintf(out, "%.9g ", r[i]);
        std::fprintf(out, "\n");
    }
    std::fclose(out);
    std::printf("OK colors=%u\n", ps.color_outputs);
    return 0;
}
