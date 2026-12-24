// Vulkan frame composite (see VkComposite.h). One batched draw list per frame, submitted on the
// game's present queue between its last submit and the present.

#include "VkComposite.h"

#include "Present.h"
#include "VkShaders.h"
#include "MarkerShare.h"
#include "CaptureShare.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#undef CreateSemaphore
#include <cmath>
#include <cstddef>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <vector>

#pragma comment(lib, "gdi32.lib")

namespace rtx::vkcomposite {
namespace {

struct Vertex { float x, y, z, u, v, r, g, b, a; };
struct Batch  { int tex; int mode; std::uint32_t first, count; };
// Mirrors the shader block under std430: the vec2 after `mode` is 8-byte aligned, hence the pad.
struct PushConst { float sx, sy, tx, ty; std::int32_t mode; std::int32_t pad; float dsx, dsy; float a, b, bias, fade; float view[4]; float up[4]; float east[4]; float north[4]; };
static_assert(sizeof(PushConst) == 112, "push constant block layout");
static_assert(offsetof(PushConst, dsx) == 24 && offsetof(PushConst, a) == 32 && offsetof(PushConst, bias) == 40 && offsetof(PushConst, fade) == 44, "push constant offsets");
constexpr float kOccludeHeight = 96.0f;       // world height above a marker from which SCENERY hides it (fully at half again); a tile is 512 across.
                                              // Characters hide it from a sixth of that, see the shader.
                                              // Tighter, and the grass on the ground cuts the grid lines.
constexpr float kOccludedAlpha = 0.5f;         // opacity kept where the scene is in front of a marker

enum Tex { kTexWhite = 0, kTexAtlas = 1, kTexUi = 2, kTexHud = 3, kTexCover = 4, kTexImage = 5, kTexCanvas = 6, kTexCount = 7 };
enum Mode { kModeStraight = 1, kModeDepth = 2, kModeReversed = 4,
            kModeShowDepth = 8, kModeFlipped = 16, kModeLinear = 32, kModeLine = 64,
            kModeTop = 128,    // not for the shader: keeps a batch out of the game's frame, see SetTopLayer
            kModeShowGap = 256 };

struct Buffer {
    VkBuffer       buf  = VK_NULL_HANDLE;
    VkDeviceMemory mem  = VK_NULL_HANDLE;
    void*          map  = nullptr;
    VkDeviceSize   size = 0;
};

struct Texture {
    VkImage         img    = VK_NULL_HANDLE;
    VkDeviceMemory  mem    = VK_NULL_HANDLE;
    VkImageView     view   = VK_NULL_HANDLE;
    VkDescriptorSet set    = VK_NULL_HANDLE;
    VkFormat        fmt    = VK_FORMAT_UNDEFINED;
    std::uint32_t   w = 0, h = 0;
    VkImageLayout   layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

struct Upload { int tex; std::uint32_t x, y, w, h; VkDeviceSize off; };

struct Image {
    VkImage         img   = VK_NULL_HANDLE;
    VkImageView     view  = VK_NULL_HANDLE;
    VkFramebuffer   fb    = VK_NULL_HANDLE;
    VkCommandBuffer cmd   = VK_NULL_HANDLE;
    VkFence         fence = VK_NULL_HANDLE;
    VkSemaphore     sem   = VK_NULL_HANDLE;
    bool            pending = false;
    Buffer          vbuf, sbuf;
    // Readbacks recorded into this image's command buffer, resolved once its fence has passed.
    Buffer          cap;          // frame capture
    std::uint32_t   capSerial = 0, capW = 0, capH = 0;
    Buffer          probe;        // depth texels at the two reference points
    bool            probePending = false;
    float           probeZ = 0.f, probeZ2 = -1.f, probeA = 0.f, probeB = 0.f;
    bool            probeHas2 = false;
};

// pipe[s][a]: s = the scenery depth is multisampled, a = the characters' depth is
struct FormatRes { VkFormat fmt; VkRenderPass rp; VkPipeline pipe[2][2]; };

struct Swapchain {
    VkSwapchainKHR     sc = VK_NULL_HANDLE;
    VkFormat           fmt = VK_FORMAT_UNDEFINED;
    std::uint32_t      w = 0, h = 0;
    std::size_t        res = 0;
    std::vector<Image> images;
};

VkDevice                         g_dev = VK_NULL_HANDLE;
DeviceFns                        g_fn{};
VkPhysicalDeviceMemoryProperties g_mem{};
std::uint32_t                    g_family = 0;
bool                             g_ready = false;
void (*g_log)(const char*, ...) = nullptr;
void (*g_cmdHook)(VkCommandBuffer) = nullptr;
bool                             g_alwaysRecord = false;
bool                             g_featDepth = true, g_featCapture = true;
unsigned                         g_stalls = 0;

VkCommandPool         g_pool      = VK_NULL_HANDLE;
VkDescriptorSetLayout g_setLayout = VK_NULL_HANDLE;
VkPipelineLayout      g_pipeLayout = VK_NULL_HANDLE;
VkDescriptorPool      g_descPool  = VK_NULL_HANDLE;
VkSampler             g_sampler   = VK_NULL_HANDLE;
VkSampler             g_depthSampler = VK_NULL_HANDLE;
VkShaderModule        g_vert = VK_NULL_HANDLE;
VkShaderModule        g_frag[2][2] = {};                    // [scene depth multisampled][character depth multisampled]

// The world markers of the last presented frames, for RecordScene. The present thread fills the
// slots in turn and names the newest; a slot comes round again only after the GPU is long done with it.
struct ViewInfo { float m[16] = {}; std::uint64_t addr = 0; float vp[4] = {}; int cw = 0, ch = 0; };
struct SceneSnap { Buffer vbuf; std::vector<Vertex> verts; ViewInfo view; std::vector<Batch> batches; std::uint32_t w = 0, h = 0, whole = 0; float a = 0.f, b = 0.f, fade = 0.f; bool depth = false; };   // whole: first vertex of a rectangle over everything
constexpr int kSceneSnaps = 8;
SceneSnap             g_sceneSnaps[kSceneSnaps];
std::atomic<int>      g_sceneNewest{ -1 };
int                   g_sceneNext = 0;                 // present thread only
ViewInfo              g_view;                          // present thread only: of the frame being built
// Where the reprojected markers are drawn from: the recording side writes one of these per frame,
// in turn, so the GPU is never still reading the one being written.
// Two per frame (the scene-pass marks and the interface-pass markers), and the game keeps several
// frames in flight; the scene and interface passes can be recorded on different threads.
constexpr int         kDrawBufs = 16;
Buffer                g_drawBufs[kDrawBufs];
int                   g_drawNext = 0;                  // under g_drawMu
std::vector<Buffer>   g_drawRetired;                   // under g_drawMu
std::mutex            g_drawMu;
unsigned              g_sceneEmptyRun = 0;             // present thread only: frames in a row without markers
constexpr unsigned    kSceneEmptyFrames = 6;
std::atomic<bool>     g_inScene{ false };
std::atomic<unsigned> g_sceneDrawnAt{ 0 };            // g_frameNo at the last RecordScene that drew
std::atomic<unsigned> g_frameNoShared{ 0 };
std::atomic<int>      g_trialWhere{ 1 };
std::atomic<unsigned> g_trialLook{ 0 };
// pipelines built against render passes of the game's, see RecordInPass
struct GamePassPipes { VkRenderPass rp; VkPipeline pipe[2][2]; };
std::vector<GamePassPipes> g_gamePipes;
std::mutex            g_gamePipesMu;
std::vector<FormatRes> g_formats;
std::vector<Swapchain> g_chains;
Texture               g_tex[kTexCount];

// Scene depth (the game's image; we only own the view).
VkImage         g_depthImg = VK_NULL_HANDLE;
VkFormat        g_depthFmt = VK_FORMAT_UNDEFINED;
VkImageLayout   g_depthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
VkSampleCountFlagBits g_depthSamples = VK_SAMPLE_COUNT_1_BIT;
VkImage         g_refusedImg = VK_NULL_HANDLE;
VkImageView     g_depthView = VK_NULL_HANDLE;
VkDescriptorSet g_depthSet = VK_NULL_HANDLE;
// The characters' depth (the game's image; we own only the view). Absent: the scenery's is bound in its place.
VkImage         g_actorImg = VK_NULL_HANDLE;
VkFormat        g_actorFmt = VK_FORMAT_UNDEFINED;
VkImageLayout   g_actorLayout = VK_IMAGE_LAYOUT_UNDEFINED;
VkSampleCountFlagBits g_actorSamples = VK_SAMPLE_COUNT_1_BIT;
VkImage         g_actorRefused = VK_NULL_HANDLE;
bool            g_actorActive = false;           // drawn into this frame; the view is kept across frames without it
VkImageView     g_actorView = VK_NULL_HANDLE;
VkDescriptorSet g_actorSet = VK_NULL_HANDLE;
std::uint32_t   g_depthFlags = 0;
float           g_ref[8] = { -1.f, -1.f, -1.f, 0.f, 0.f, -1.f, -1.f, -1.f };
float           g_z[4] = { -1.f, -1.f, -1.f, -1.f };
unsigned        g_frameNo = 0;

rtx::capture::Share* g_capShare = nullptr;
char g_lastSubmit[200] = "none";

std::vector<unsigned char> g_atlasCov;
int  g_atlas_w = 0, g_atlas_h = 0;
int  g_glyph_adv[rtx::marker::kGlyphLast - rtx::marker::kGlyphFirst + 1] = { 0 };
bool g_staticUploaded = false;

// Frame state (present thread).
Swapchain*          g_curChain = nullptr;
Image*              g_cur      = nullptr;
bool                g_active   = false;
std::vector<Vertex> g_verts;
std::vector<Batch>  g_batches;
std::vector<Upload> g_uploads;
VkDeviceSize        g_stageUsed = 0;

void Log(const char* fmt, ...) {
    if (!g_log) return;
    char buf[400];
    va_list ap; va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    g_log("%s", buf);
}

std::uint32_t FindMemType(std::uint32_t bits, VkMemoryPropertyFlags want) {
    for (std::uint32_t i = 0; i < g_mem.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (g_mem.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

void DestroyBuffer(Buffer& b) {
    if (b.map) { g_fn.UnmapMemory(g_dev, b.mem); b.map = nullptr; }
    if (b.buf) g_fn.DestroyBuffer(g_dev, b.buf, nullptr);
    if (b.mem) g_fn.FreeMemory(g_dev, b.mem, nullptr);
    b = Buffer{};
}

bool CreateHostBuffer(Buffer& b, VkDeviceSize size, VkBufferUsageFlags usage) {
    DestroyBuffer(b);
    VkBufferCreateInfo ci{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    ci.size = size; ci.usage = usage; ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (g_fn.CreateBuffer(g_dev, &ci, nullptr, &b.buf) != VK_SUCCESS) return false;
    VkMemoryRequirements req{}; g_fn.GetBufferMemoryRequirements(g_dev, b.buf, &req);
    VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = FindMemType(req.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX ||
        g_fn.AllocateMemory(g_dev, &ai, nullptr, &b.mem) != VK_SUCCESS ||
        g_fn.BindBufferMemory(g_dev, b.buf, b.mem, 0) != VK_SUCCESS ||
        g_fn.MapMemory(g_dev, b.mem, 0, VK_WHOLE_SIZE, 0, &b.map) != VK_SUCCESS) {
        DestroyBuffer(b); return false;
    }
    b.size = size;
    return true;
}

// Growth keeps the first `live` bytes: staging data queued earlier in the frame still refers to them.
bool EnsureBuffer(Buffer& b, VkDeviceSize need, VkBufferUsageFlags usage, VkDeviceSize live = 0) {
    if (b.buf && b.size >= need) return true;
    VkDeviceSize sz = b.size ? b.size : (VkDeviceSize)(1u << 20);
    while (sz < need) sz *= 2;
    Buffer fresh;
    if (!CreateHostBuffer(fresh, sz, usage)) return false;
    if (live && b.map) std::memcpy(fresh.map, b.map, (size_t)(live < b.size ? live : b.size));
    DestroyBuffer(b);
    b = fresh;
    return true;
}

void WriteSet(VkDescriptorSet set, VkSampler sampler, VkImageView view, VkImageLayout layout) {
    VkDescriptorImageInfo di{ sampler, view, layout };
    VkWriteDescriptorSet wr{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    wr.dstSet = set; wr.dstBinding = 0; wr.descriptorCount = 1;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr.pImageInfo = &di;
    g_fn.UpdateDescriptorSets(g_dev, 1, &wr, 0, nullptr);
}

void DestroyTexture(Texture& t) {
    if (t.view) g_fn.DestroyImageView(g_dev, t.view, nullptr);
    if (t.img)  g_fn.DestroyImage(g_dev, t.img, nullptr);
    if (t.mem)  g_fn.FreeMemory(g_dev, t.mem, nullptr);
    VkDescriptorSet keep = t.set;
    t = Texture{};
    t.set = keep;
}

bool CreateTexture(Texture& t, VkFormat fmt, std::uint32_t w, std::uint32_t h, bool coverage) {
    DestroyTexture(t);
    VkImageCreateInfo ci{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = fmt;
    ci.extent = { w, h, 1 }; ci.mipLevels = 1; ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (g_fn.CreateImage(g_dev, &ci, nullptr, &t.img) != VK_SUCCESS) return false;
    VkMemoryRequirements req{}; g_fn.GetImageMemoryRequirements(g_dev, t.img, &req);
    VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = FindMemType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX) ai.memoryTypeIndex = FindMemType(req.memoryTypeBits, 0);
    if (ai.memoryTypeIndex == UINT32_MAX ||
        g_fn.AllocateMemory(g_dev, &ai, nullptr, &t.mem) != VK_SUCCESS ||
        g_fn.BindImageMemory(g_dev, t.img, t.mem, 0) != VK_SUCCESS) { DestroyTexture(t); return false; }
    VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = t.img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt;
    if (coverage) vi.components = { VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R };
    vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    if (g_fn.CreateImageView(g_dev, &vi, nullptr, &t.view) != VK_SUCCESS) { DestroyTexture(t); return false; }
    t.fmt = fmt; t.w = w; t.h = h; t.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    WriteSet(t.set, g_sampler, t.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return true;
}

// Readbacks recorded into an image's command buffer land here once its fence has passed.
void FinishReadbacks(Image& im) {
    if (im.capSerial && im.cap.map && g_capShare) {
        rtx::capture::Share* sh = g_capShare;
        const std::uint32_t stride = im.capW * 4;
        if ((std::size_t)stride * im.capH <= rtx::capture::kMaxBytes) {
            std::memcpy(sh->pixels, im.cap.map, (size_t)stride * im.capH);
            sh->width = im.capW; sh->height = im.capH; sh->stride = stride;
            MemoryBarrier();
            sh->done = im.capSerial;
        }
        im.capSerial = 0;
    }
    if (im.probePending && im.probe.map) {
        static unsigned s_logged = 0;
        float d = 0.f, d2 = 0.f; std::memcpy(&d, im.probe.map, 4); std::memcpy(&d2, static_cast<std::uint8_t*>(im.probe.map) + 16, 4);
        auto dist = [&](float z) { double q = (double)z + (double)im.probeA; return (im.probeB != 0.f && std::fabs(q) > 1e-12) ? (double)im.probeB / q : 0.0; };
        if (s_logged < 16) {
            ++s_logged;
            Log("depth calibration: player px scene %.6f marker %.6f (view dist %.1f vs %.1f); ground px scene %.6f marker %.6f (view dist %.1f vs %.1f); a %.9g b %.9g",
                (double)d, (double)im.probeZ, dist(d), dist(im.probeZ),
                (double)(im.probeHas2 ? d2 : -1.f), (double)im.probeZ2, im.probeHas2 ? dist(d2) : 0.0, im.probeHas2 ? dist(im.probeZ2) : 0.0, (double)im.probeA, (double)im.probeB);
        }
        im.probePending = false;
    }
}

void WaitImage(Image& im) {
    if (!im.pending) return;
    g_fn.WaitForFences(g_dev, 1, &im.fence, VK_TRUE, 2000000000ull);
    g_fn.ResetFences(g_dev, 1, &im.fence);
    im.pending = false;
    FinishReadbacks(im);
}

void WaitAll() {
    for (auto& c : g_chains) for (auto& im : c.images) WaitImage(im);
}

void DropDepthView() {
    if (!g_depthView) return;
    WaitAll();
    g_fn.DestroyImageView(g_dev, g_depthView, nullptr);
    g_depthView = VK_NULL_HANDLE;
    if (g_tex[kTexWhite].view) WriteSet(g_depthSet, g_sampler, g_tex[kTexWhite].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}
void DropActorView() {
    if (!g_actorView) return;
    WaitAll();
    g_fn.DestroyImageView(g_dev, g_actorView, nullptr);
    g_actorView = VK_NULL_HANDLE;
    if (g_tex[kTexWhite].view) WriteSet(g_actorSet, g_sampler, g_tex[kTexWhite].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}
// Which shader build a draw needs, and the set to bind as the characters' depth: without one of
// its own the scenery's is bound twice, so the two reads agree and nothing is hidden by it.
bool ActorUsable() { return g_actorActive && g_actorImg && g_actorView && g_actorLayout != VK_IMAGE_LAYOUT_UNDEFINED && g_actorImg != g_depthImg; }
int  ActorMSIndex() { return ActorUsable() ? (g_actorSamples != VK_SAMPLE_COUNT_1_BIT ? 1 : 0) : (g_depthSamples != VK_SAMPLE_COUNT_1_BIT ? 1 : 0); }
VkDescriptorSet ActorSet() { return ActorUsable() ? g_actorSet : g_depthSet; }

std::size_t ResForFormat(VkFormat fmt) {
    for (std::size_t i = 0; i < g_formats.size(); ++i) if (g_formats[i].fmt == fmt) return i;

    VkAttachmentDescription att{};
    att.format = fmt; att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR; att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkAttachmentReference ref{ 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sp{};
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sp.colorAttachmentCount = 1; sp.pColorAttachments = &ref;
    VkSubpassDependency dep[2]{};
    dep[0].srcSubpass = VK_SUBPASS_EXTERNAL; dep[0].dstSubpass = 0;
    dep[0].srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT; dep[0].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    dep[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[1].srcSubpass = 0; dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dep[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[1].dstStageMask = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT; dep[1].dstAccessMask = 0;
    VkRenderPassCreateInfo rpi{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    rpi.attachmentCount = 1; rpi.pAttachments = &att; rpi.subpassCount = 1; rpi.pSubpasses = &sp;
    rpi.dependencyCount = 2; rpi.pDependencies = dep;
    VkRenderPass rp = VK_NULL_HANDLE;
    if (g_fn.CreateRenderPass(g_dev, &rpi, nullptr, &rp) != VK_SUCCESS) return SIZE_MAX;

    VkPipelineShaderStageCreateInfo st[2]{};
    st[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = g_vert; st[0].pName = "main";
    st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = g_frag[0][0]; st[1].pName = "main";
    VkVertexInputBindingDescription bind{ 0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription attr[4] = {
        { 0, 0, VK_FORMAT_R32G32_SFLOAT, 0 },
        { 1, 0, VK_FORMAT_R32G32_SFLOAT, 12 },
        { 2, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 20 },
        { 3, 0, VK_FORMAT_R32_SFLOAT, 8 },
    };
    VkPipelineVertexInputStateCreateInfo vin{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    vin.vertexBindingDescriptionCount = 1; vin.pVertexBindingDescriptions = &bind;
    vin.vertexAttributeDescriptionCount = 4; vin.pVertexAttributeDescriptions = attr;
    VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vp.viewportCount = 1; vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE; rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState ba{};
    ba.blendEnable = VK_TRUE;
    ba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE; ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    ba.colorBlendOp = VK_BLEND_OP_ADD;
    ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE; ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    ba.alphaBlendOp = VK_BLEND_OP_ADD;
    ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = 1; cb.pAttachments = &ba;
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo ds{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    ds.dynamicStateCount = 2; ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo pi{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    pi.stageCount = 2; pi.pStages = st; pi.pVertexInputState = &vin; pi.pInputAssemblyState = &ia;
    pi.pViewportState = &vp; pi.pRasterizationState = &rs; pi.pMultisampleState = &ms;
    pi.pColorBlendState = &cb; pi.pDynamicState = &ds; pi.layout = g_pipeLayout;
    pi.renderPass = rp; pi.subpass = 0;
    FormatRes res{ fmt, rp, {} };
    for (int sm = 0; sm < 2; ++sm) for (int am = 0; am < 2; ++am) {
        if (!g_frag[sm][am]) continue;
        st[1].module = g_frag[sm][am];
        if (g_fn.CreateGraphicsPipelines(g_dev, VK_NULL_HANDLE, 1, &pi, nullptr, &res.pipe[sm][am]) != VK_SUCCESS) res.pipe[sm][am] = VK_NULL_HANDLE;
    }
    if (!res.pipe[0][0]) { g_fn.DestroyRenderPass(g_dev, rp, nullptr); return SIZE_MAX; }
    g_formats.push_back(res);
    return g_formats.size() - 1;
}

void BuildGlyphAtlas() {
    const int first = rtx::marker::kGlyphFirst, last = rtx::marker::kGlyphLast;
    const int cols  = rtx::marker::kGlyphCols;
    const int cw    = rtx::marker::kGlyphCellW, chh = rtx::marker::kGlyphCellH;
    const int count = last - first + 1;
    const int rows  = (count + cols - 1) / cols;
    const int aw = cols * cw, ah = rows * chh;

    HDC memDC = CreateCompatibleDC(nullptr);
    if (!memDC) return;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = aw; bi.bmiHeader.biHeight = -ah;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(memDC, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dib || !bits) { DeleteDC(memDC); return; }
    HGDIOBJ oldBmp = SelectObject(memDC, dib);
    std::memset(bits, 0, (size_t)aw * ah * 4);
    HFONT font = CreateFontW(-(chh - 13), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                             ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    HGDIOBJ oldFont = font ? SelectObject(memDC, font) : nullptr;
    SetTextColor(memDC, RGB(255, 255, 255));
    SetBkMode(memDC, TRANSPARENT);
    for (int i = 0; i < count; ++i) {
        wchar_t wc = (wchar_t)(first + i);
        int col = i % cols, row = i / cols;
        SIZE sz{};
        GetTextExtentPoint32W(memDC, &wc, 1, &sz);
        int adv = sz.cx; if (adv < 1) adv = 1; if (adv > cw) adv = cw;
        g_glyph_adv[i] = adv;
        TextOutW(memDC, col * cw, row * chh + (chh - sz.cy) / 2, &wc, 1);
    }
    GdiFlush();
    // the launcher sizes labels from these rather than estimating
    rtx::present::PublishGlyphWidths(g_glyph_adv, count, chh - 13);
    g_atlasCov.resize((size_t)aw * ah);
    const unsigned char* src = static_cast<const unsigned char*>(bits);
    for (size_t i = 0; i < g_atlasCov.size(); ++i) g_atlasCov[i] = src[i * 4];
    if (oldFont) SelectObject(memDC, oldFont);
    if (font) DeleteObject(font);
    SelectObject(memDC, oldBmp);
    DeleteObject(dib);
    DeleteDC(memDC);
    g_atlas_w = aw; g_atlas_h = ah;
}

void* Stage(VkDeviceSize bytes, VkDeviceSize* off) {
    if (!g_cur) return nullptr;
    VkDeviceSize start = (g_stageUsed + 15) & ~(VkDeviceSize)15;
    if (!EnsureBuffer(g_cur->sbuf, start + bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, g_stageUsed)) return nullptr;
    *off = start;
    g_stageUsed = start + bytes;
    return static_cast<std::uint8_t*>(g_cur->sbuf.map) + start;
}

void QueueUpload(int tex, const void* px, std::uint32_t x, std::uint32_t y,
                 std::uint32_t w, std::uint32_t h, std::uint32_t bpp, std::uint32_t srcStride) {
    VkDeviceSize off = 0;
    std::uint8_t* dst = static_cast<std::uint8_t*>(Stage((VkDeviceSize)w * h * bpp, &off));
    if (!dst) return;
    const std::uint8_t* s = static_cast<const std::uint8_t*>(px);
    const std::uint32_t row = w * bpp;
    if (srcStride == row) std::memcpy(dst, s, (size_t)row * h);
    else for (std::uint32_t r = 0; r < h; ++r) std::memcpy(dst + (size_t)r * row, s + (size_t)r * srcStride, row);
    g_uploads.push_back({ tex, x, y, w, h, off });
}

void ImageBarrier(VkCommandBuffer cmd, VkImage img, VkImageAspectFlags aspect,
                  VkImageLayout from, VkImageLayout to,
                  VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                  VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) {
    VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = srcAccess; b.dstAccessMask = dstAccess;
    b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img; b.subresourceRange = { aspect, 0, 1, 0, 1 };
    g_fn.CmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}


void Barrier(VkCommandBuffer cmd, Texture& t, VkImageLayout to,
             VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
             VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) {
    ImageBarrier(cmd, t.img, VK_IMAGE_ASPECT_COLOR_BIT, t.layout, to, srcStage, srcAccess, dstStage, dstAccess);
    t.layout = to;
}

inline bool Drawing() { return g_active && g_cur != nullptr; }
// Layout transitions must cover every aspect the format has; the sampled view stays depth-only.
inline VkImageAspectFlags DepthAspects() {
    return (g_depthFmt == VK_FORMAT_D24_UNORM_S8_UINT || g_depthFmt == VK_FORMAT_D32_SFLOAT_S8_UINT || g_depthFmt == VK_FORMAT_D16_UNORM_S8_UINT)
        ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) : VK_IMAGE_ASPECT_DEPTH_BIT;
}

// Borrow and return the characters' depth around a read, alongside the scenery's.
void ActorBarrierIn(VkCommandBuffer cmd) {
    if (!ActorUsable()) return;
    ImageBarrier(cmd, g_actorImg, DepthAspects(), g_actorLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
}
void ActorBarrierOut(VkCommandBuffer cmd) {
    if (!ActorUsable()) return;
    ImageBarrier(cmd, g_actorImg, DepthAspects(), VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, g_actorLayout,
                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
}
inline bool DepthOn() { return g_featDepth && (g_depthFlags & rtx::marker::kFlagDepth) && g_depthView != VK_NULL_HANDLE && g_ref[4] != 0.f; }

bool g_topLayer = true;    // until a marker says otherwise
int DrawMode(int texMode) {
    int m = texMode;
    if (g_topLayer) m |= kModeTop;
    if (DepthOn()) {
        m |= kModeDepth;
        if (g_depthFlags & rtx::marker::kFlagDepthReversed) m |= kModeReversed;
    }
    return m;
}

void Push(int tex, int mode, const Vertex* v, std::uint32_t n) {
    if (g_batches.empty() || g_batches.back().tex != tex || g_batches.back().mode != mode)
        g_batches.push_back({ tex, mode, (std::uint32_t)g_verts.size(), 0 });
    g_verts.insert(g_verts.end(), v, v + n);
    g_batches.back().count += n;
}

// Corners TL, TR, BL, BR with a depth per corner.
void PushQuad(int tex, int mode, const float* px, const float* py, const float* pz, const float* u, const float* v,
              float r, float g, float b, float a) {
    Vertex q[6] = {
        { px[0], py[0], pz[0], u[0], v[0], r, g, b, a }, { px[1], py[1], pz[1], u[1], v[1], r, g, b, a }, { px[2], py[2], pz[2], u[2], v[2], r, g, b, a },
        { px[1], py[1], pz[1], u[1], v[1], r, g, b, a }, { px[3], py[3], pz[3], u[3], v[3], r, g, b, a }, { px[2], py[2], pz[2], u[2], v[2], r, g, b, a },
    };
    Push(tex, mode, q, 6);
}

void PushRect(int tex, int mode, float x0, float y0, float x1, float y1,
              float u0, float v0, float u1, float v1, float r, float g, float b, float a, float z = -1.f) {
    const float px[4] = { x0, x1, x0, x1 }, py[4] = { y0, y0, y1, y1 }, pz[4] = { z, z, z, z };
    const float u[4] = { u0, u1, u0, u1 }, v[4] = { v0, v0, v1, v1 };
    PushQuad(tex, mode, px, py, pz, u, v, r, g, b, a);
}

void RoundFill(float x, float y, float w, float h, float rad, float r, float g, float b, float a, float z, int mode = -1) {
    if (w <= 0.f || h <= 0.f) return;
    if (mode < 0) mode = DrawMode(0);
    float maxr = (w < h ? w : h) * 0.5f;
    if (rad > maxr) rad = maxr;
    if (rad < 0.f)  rad = 0.f;
    const int SEG = 5;
    const float ccx[4] = { x + rad, x + w - rad, x + w - rad, x + rad     };
    const float ccy[4] = { y + rad, y + rad,     y + h - rad, y + h - rad };
    const float a0[4]  = { 3.14159265f, 4.71238898f, 0.0f, 1.57079633f };
    const float cenx = x + w * 0.5f, ceny = y + h * 0.5f;
    float ring[2 * 4 * (SEG + 1)]; int n = 0;
    for (int c = 0; c < 4; ++c)
        for (int s = 0; s <= SEG; ++s) {
            float ang = a0[c] + 1.57079633f * (float)s / (float)SEG;
            ring[n * 2] = ccx[c] + rad * (float)std::cos(ang);
            ring[n * 2 + 1] = ccy[c] + rad * (float)std::sin(ang);
            ++n;
        }
    Vertex tri[3 * 4 * (SEG + 1)];
    int t = 0;
    for (int i = 0; i < n; ++i) {
        int j = (i + 1) % n;
        tri[t++] = { cenx, ceny, z, 0.5f, 0.5f, r, g, b, a };
        tri[t++] = { ring[i * 2], ring[i * 2 + 1], z, 0.5f, 0.5f, r, g, b, a };
        tri[t++] = { ring[j * 2], ring[j * 2 + 1], z, 0.5f, 0.5f, r, g, b, a };
    }
    Push(kTexWhite, mode, tri, (std::uint32_t)t);
}

// The band between a rounded rectangle and the same one inset by `bw`: a border that leaves the inside
// to a fill of its own, so a see-through fill never shows the border colour through it.
void RoundRing(float x, float y, float w, float h, float rad, float bw, float r, float g, float b, float a, int mode) {
    if (w <= 0.f || h <= 0.f || bw <= 0.f) return;
    const float maxr = (w < h ? w : h) * 0.5f;
    if (rad > maxr) rad = maxr;
    if (rad < 0.f) rad = 0.f;
    if (bw > maxr) bw = maxr;
    const float irad = rad > bw ? rad - bw : 0.f;
    const int SEG = 5, N = 4 * (SEG + 1);
    const float ox[4] = { x + rad, x + w - rad, x + w - rad, x + rad };
    const float oy[4] = { y + rad, y + rad, y + h - rad, y + h - rad };
    const float ix[4] = { x + bw + irad, x + w - bw - irad, x + w - bw - irad, x + bw + irad };
    const float iy[4] = { y + bw + irad, y + bw + irad, y + h - bw - irad, y + h - bw - irad };
    const float a0[4] = { 3.14159265f, 4.71238898f, 0.0f, 1.57079633f };
    float out[2 * N], in[2 * N];
    int n = 0;
    for (int c = 0; c < 4; ++c)
        for (int s = 0; s <= SEG; ++s, ++n) {
            const float ang = a0[c] + 1.57079633f * (float)s / (float)SEG;
            const float cs = (float)std::cos(ang), sn = (float)std::sin(ang);
            out[n * 2] = ox[c] + rad * cs;  out[n * 2 + 1] = oy[c] + rad * sn;
            in[n * 2] = ix[c] + irad * cs;  in[n * 2 + 1] = iy[c] + irad * sn;
        }
    Vertex tri[6 * N];
    int t = 0;
    for (int i = 0; i < N; ++i) {
        const int j = (i + 1) % N;
        tri[t++] = { out[i * 2], out[i * 2 + 1], -1.f, 0.5f, 0.5f, r, g, b, a };
        tri[t++] = { out[j * 2], out[j * 2 + 1], -1.f, 0.5f, 0.5f, r, g, b, a };
        tri[t++] = { in[i * 2], in[i * 2 + 1], -1.f, 0.5f, 0.5f, r, g, b, a };
        tri[t++] = { out[j * 2], out[j * 2 + 1], -1.f, 0.5f, 0.5f, r, g, b, a };
        tri[t++] = { in[j * 2], in[j * 2 + 1], -1.f, 0.5f, 0.5f, r, g, b, a };
        tri[t++] = { in[i * 2], in[i * 2 + 1], -1.f, 0.5f, 0.5f, r, g, b, a };
    }
    Push(kTexWhite, mode, tri, (std::uint32_t)t);
}

void GlyphRun(const char* s, int len, float penX, float gTop, float scale, float cellH, float track,
              float r, float g, float b, float a, float z) {
    const int first = rtx::marker::kGlyphFirst, last = rtx::marker::kGlyphLast;
    const int cols  = rtx::marker::kGlyphCols;
    const int cw = rtx::marker::kGlyphCellW, chh = rtx::marker::kGlyphCellH;
    for (int k = 0; k < len; ++k) {
        unsigned char ch = (unsigned char)s[k];
        if (ch < first || ch > last) continue;
        int cell = ch - first;
        int adv  = g_glyph_adv[cell];
        int col  = cell % cols, row = cell / cols;
        float u0 = (float)(col * cw)        / (float)g_atlas_w;
        float u1 = (float)(col * cw + adv)  / (float)g_atlas_w;
        float v0 = (float)(row * chh)       / (float)g_atlas_h;
        float v1 = (float)(row * chh + chh) / (float)g_atlas_h;
        float gw = adv * scale;
        PushRect(kTexAtlas, DrawMode(0), penX, gTop, penX + gw, gTop + cellH, u0, v0, u1, v1, r, g, b, a, z);
        penX += gw + track;
    }
}

float RunWidth(const char* s, int len, float scale, float track) {
    const int first = rtx::marker::kGlyphFirst, last = rtx::marker::kGlyphLast;
    float tw = 0.0f; int glyphs = 0;
    for (int k = 0; k < len; ++k) {
        unsigned char ch = (unsigned char)s[k];
        if (ch < first || ch > last) continue;
        tw += g_glyph_adv[ch - first] * scale + track;
        ++glyphs;
    }
    if (glyphs && tw > track) tw -= track;
    return glyphs ? tw : -1.0f;
}

}  // namespace

void SetLog(void (*log)(const char*, ...)) { g_log = log; }
void Note(const char* line) { Log("%s", line); }
void SetCmdHook(void (*hook)(VkCommandBuffer)) { g_cmdHook = hook; }
void SetAlwaysRecord(bool on) { g_alwaysRecord = on; }
void SetFeatures(bool depth, bool capture) { g_featDepth = depth; g_featCapture = capture; }
void SetCaptureShare(void* share) { g_capShare = static_cast<rtx::capture::Share*>(share); }

bool Init(VkDevice dev, const DeviceFns& fns,
          const VkPhysicalDeviceMemoryProperties& mem, std::uint32_t queueFamily) {
    if (g_ready) return true;
    g_dev = dev; g_fn = fns; g_mem = mem; g_family = queueFamily;

    VkCommandPoolCreateInfo pci{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; pci.queueFamilyIndex = queueFamily;
    if (g_fn.CreateCommandPool(g_dev, &pci, nullptr, &g_pool) != VK_SUCCESS) return false;

    VkDescriptorSetLayoutBinding lb{ 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };
    VkDescriptorSetLayoutCreateInfo li{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    li.bindingCount = 1; li.pBindings = &lb;
    if (g_fn.CreateDescriptorSetLayout(g_dev, &li, nullptr, &g_setLayout) != VK_SUCCESS) { Shutdown(); return false; }

    VkPushConstantRange pcr{ VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PushConst) };
    VkDescriptorSetLayout threeSets[3] = { g_setLayout, g_setLayout, g_setLayout };   // texture, scenery depth, characters' depth
    VkPipelineLayoutCreateInfo pli{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    pli.setLayoutCount = 3; pli.pSetLayouts = threeSets; pli.pushConstantRangeCount = 1; pli.pPushConstantRanges = &pcr;
    if (g_fn.CreatePipelineLayout(g_dev, &pli, nullptr, &g_pipeLayout) != VK_SUCCESS) { Shutdown(); return false; }

    constexpr std::uint32_t nsets = kTexCount + 2;
    VkDescriptorPoolSize ps{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, nsets };
    VkDescriptorPoolCreateInfo dpi{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dpi.maxSets = nsets; dpi.poolSizeCount = 1; dpi.pPoolSizes = &ps;
    if (g_fn.CreateDescriptorPool(g_dev, &dpi, nullptr, &g_descPool) != VK_SUCCESS) { Shutdown(); return false; }
    VkDescriptorSetLayout layouts[nsets];
    for (auto& l : layouts) l = g_setLayout;
    VkDescriptorSet sets[nsets];
    VkDescriptorSetAllocateInfo dai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    dai.descriptorPool = g_descPool; dai.descriptorSetCount = nsets; dai.pSetLayouts = layouts;
    if (g_fn.AllocateDescriptorSets(g_dev, &dai, sets) != VK_SUCCESS) { Shutdown(); return false; }
    for (int i = 0; i < kTexCount; ++i) g_tex[i].set = sets[i];
    g_depthSet = sets[kTexCount];
    g_actorSet = sets[kTexCount + 1];

    VkSamplerCreateInfo si{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    si.magFilter = VK_FILTER_LINEAR; si.minFilter = VK_FILTER_LINEAR; si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; si.maxLod = 0.0f;
    if (g_fn.CreateSampler(g_dev, &si, nullptr, &g_sampler) != VK_SUCCESS) { Shutdown(); return false; }
    si.magFilter = VK_FILTER_NEAREST; si.minFilter = VK_FILTER_NEAREST;
    if (g_fn.CreateSampler(g_dev, &si, nullptr, &g_depthSampler) != VK_SUCCESS) { Shutdown(); return false; }

    VkShaderModuleCreateInfo smi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    smi.codeSize = sizeof(rtx::vkshaders::kVert); smi.pCode = rtx::vkshaders::kVert;
    if (g_fn.CreateShaderModule(g_dev, &smi, nullptr, &g_vert) != VK_SUCCESS) { Shutdown(); return false; }
    struct { const std::uint32_t* code; std::size_t size; int sm, am; } frags[4] = {
        { rtx::vkshaders::kFragScene00, sizeof(rtx::vkshaders::kFragScene00), 0, 0 }, { rtx::vkshaders::kFragScene10, sizeof(rtx::vkshaders::kFragScene10), 1, 0 },
        { rtx::vkshaders::kFragScene01, sizeof(rtx::vkshaders::kFragScene01), 0, 1 }, { rtx::vkshaders::kFragScene11, sizeof(rtx::vkshaders::kFragScene11), 1, 1 },
    };
    for (const auto& f : frags) {
        smi.codeSize = f.size; smi.pCode = f.code;
        if (g_fn.CreateShaderModule(g_dev, &smi, nullptr, &g_frag[f.sm][f.am]) != VK_SUCCESS) g_frag[f.sm][f.am] = VK_NULL_HANDLE;
    }
    if (!g_frag[0][0]) { Shutdown(); return false; }

    BuildGlyphAtlas();
    if (!CreateTexture(g_tex[kTexWhite], VK_FORMAT_R8G8B8A8_UNORM, 1, 1, false)) { Shutdown(); return false; }
    if (g_atlas_w > 0 && !CreateTexture(g_tex[kTexAtlas], VK_FORMAT_R8_UNORM, g_atlas_w, g_atlas_h, true)) { Shutdown(); return false; }
    WriteSet(g_depthSet, g_sampler, g_tex[kTexWhite].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    g_staticUploaded = false;
    g_ready = true;
    return true;
}

bool Ready() { return g_ready; }

const char* LastSubmit() { return g_lastSubmit; }

void SetSceneDepth(VkImage img, VkFormat fmt, VkImageLayout layout, VkImageUsageFlags usage, VkSampleCountFlagBits samples, VkImageCreateFlags flags) {
    if (!g_ready) return;
    if (img == g_depthImg && fmt == g_depthFmt) { g_depthLayout = layout; return; }
    DropDepthView();
    g_depthImg = img; g_depthFmt = fmt; g_depthLayout = layout;
    if (!img || layout == VK_IMAGE_LAYOUT_UNDEFINED) return;
    // Only an image the driver allows us to sample and copy from: single-sampled, sampled usage,
    // transfer source for the calibration probe, not transient, and a known plain depth format.
    const bool depthFmt = fmt == VK_FORMAT_D32_SFLOAT || fmt == VK_FORMAT_D16_UNORM || fmt == VK_FORMAT_D24_UNORM_S8_UINT || fmt == VK_FORMAT_D32_SFLOAT_S8_UINT;
    const bool msOk = samples == VK_SAMPLE_COUNT_1_BIT || (g_frag[1][0] && samples <= VK_SAMPLE_COUNT_8_BIT);
    const bool ok = depthFmt && msOk && (usage & VK_IMAGE_USAGE_SAMPLED_BIT) && !(usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT);
    if (!ok) {
        if (img != g_refusedImg) {
            g_refusedImg = img;
            Log("scene depth image %p refused: format %d usage 0x%x samples %d flags 0x%x", (void*)img, (int)fmt, (unsigned)usage, (int)samples, (unsigned)flags);
        }
        g_depthImg = VK_NULL_HANDLE; g_depthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        return;
    }
    g_depthSamples = samples;
    VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt;
    vi.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
    if (g_fn.CreateImageView(g_dev, &vi, nullptr, &g_depthView) != VK_SUCCESS) { g_depthView = VK_NULL_HANDLE; return; }
    WriteSet(g_depthSet, g_depthSampler, g_depthView, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    Log("scene depth image %p format %d, layout %d, usage 0x%x, samples %d", (void*)img, (int)fmt, (int)layout, (unsigned)usage, (int)samples);
}

void SetActorDepth(VkImage img, VkFormat fmt, VkImageLayout layout, VkImageUsageFlags usage, VkSampleCountFlagBits samples) {
    if (!g_ready) return;
    if (img == g_actorImg && fmt == g_actorFmt) { g_actorLayout = layout; return; }
    DropActorView();
    g_actorImg = img; g_actorFmt = fmt; g_actorLayout = layout;
    if (!img || layout == VK_IMAGE_LAYOUT_UNDEFINED) return;
    const bool depthFmt = fmt == VK_FORMAT_D32_SFLOAT || fmt == VK_FORMAT_D16_UNORM || fmt == VK_FORMAT_D24_UNORM_S8_UINT || fmt == VK_FORMAT_D32_SFLOAT_S8_UINT;
    const bool msOk = samples == VK_SAMPLE_COUNT_1_BIT || (g_frag[0][1] && samples <= VK_SAMPLE_COUNT_8_BIT);
    if (!(depthFmt && msOk && (usage & VK_IMAGE_USAGE_SAMPLED_BIT) && !(usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT))) {
        if (img != g_actorRefused) { g_actorRefused = img; Log("character depth image %p refused: format %d usage 0x%x samples %d", (void*)img, (int)fmt, (unsigned)usage, (int)samples); }
        g_actorImg = VK_NULL_HANDLE; g_actorLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        return;
    }
    g_actorSamples = samples;
    VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt;
    vi.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
    if (g_fn.CreateImageView(g_dev, &vi, nullptr, &g_actorView) != VK_SUCCESS) { g_actorView = VK_NULL_HANDLE; return; }
    WriteSet(g_actorSet, g_depthSampler, g_actorView, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    Log("character depth image %p format %d, layout %d, usage 0x%x, samples %d", (void*)img, (int)fmt, (int)layout, (unsigned)usage, (int)samples);
}

void SetActorActive(bool on) { g_actorActive = on; }

void OnImageDestroyed(VkImage img) {
    if (!g_ready) return;
    if (img == g_depthImg) { DropDepthView(); g_depthImg = VK_NULL_HANDLE; g_depthFmt = VK_FORMAT_UNDEFINED; g_depthLayout = VK_IMAGE_LAYOUT_UNDEFINED; }
    if (img == g_actorImg) { DropActorView(); g_actorImg = VK_NULL_HANDLE; g_actorFmt = VK_FORMAT_UNDEFINED; g_actorLayout = VK_IMAGE_LAYOUT_UNDEFINED; }
}

void SetDepthMode(std::uint32_t flags, const float* ref) {
    g_depthFlags = flags;
    for (int i = 0; i < 8; ++i) g_ref[i] = ref ? ref[i] : -1.f;
}

void SetDepth(const float* z4) {
    if (!z4) { for (auto& z : g_z) z = -1.f; return; }
    for (int i = 0; i < 4; ++i) g_z[i] = z4[i];
}

void UnregisterSwapchain(VkSwapchainKHR sc) {
    for (size_t i = 0; i < g_chains.size(); ++i) {
        if (g_chains[i].sc != sc) continue;
        Swapchain& c = g_chains[i];
        for (auto& im : c.images) {
            WaitImage(im);
            if (im.fb)    g_fn.DestroyFramebuffer(g_dev, im.fb, nullptr);
            if (im.view)  g_fn.DestroyImageView(g_dev, im.view, nullptr);
            if (im.sem)   g_fn.DestroySemaphore(g_dev, im.sem, nullptr);
            if (im.fence) g_fn.DestroyFence(g_dev, im.fence, nullptr);
            if (im.cmd)   g_fn.FreeCommandBuffers(g_dev, g_pool, 1, &im.cmd);
            DestroyBuffer(im.vbuf);
            DestroyBuffer(im.sbuf);
            DestroyBuffer(im.cap);
            DestroyBuffer(im.probe);
        }
        g_chains.erase(g_chains.begin() + (std::ptrdiff_t)i);
        g_curChain = nullptr; g_cur = nullptr;
        return;
    }
}

bool RegisterSwapchain(VkSwapchainKHR sc, VkFormat fmt, std::uint32_t w, std::uint32_t h) {
    if (!g_ready || !sc || w == 0 || h == 0) return false;
    UnregisterSwapchain(sc);
    std::size_t res = ResForFormat(fmt);
    if (res == SIZE_MAX) return false;

    std::uint32_t n = 0;
    if (g_fn.GetSwapchainImagesKHR(g_dev, sc, &n, nullptr) != VK_SUCCESS || n == 0 || n > 16) return false;
    VkImage imgs[16];
    if (g_fn.GetSwapchainImagesKHR(g_dev, sc, &n, imgs) != VK_SUCCESS) return false;

    Swapchain c; c.sc = sc; c.fmt = fmt; c.w = w; c.h = h; c.res = res;
    c.images.resize(n);
    for (std::uint32_t i = 0; i < n; ++i) {
        Image& im = c.images[i];
        im.img = imgs[i];
        VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vi.image = im.img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt;
        vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkFramebufferCreateInfo fi{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
        VkCommandBufferAllocateInfo ci{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        ci.commandPool = g_pool; ci.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ci.commandBufferCount = 1;
        VkFenceCreateInfo fci{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        VkSemaphoreCreateInfo sci{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        bool ok = g_fn.CreateImageView(g_dev, &vi, nullptr, &im.view) == VK_SUCCESS;
        if (ok) {
            fi.renderPass = g_formats[res].rp; fi.attachmentCount = 1; fi.pAttachments = &im.view;
            fi.width = w; fi.height = h; fi.layers = 1;
            ok = g_fn.CreateFramebuffer(g_dev, &fi, nullptr, &im.fb) == VK_SUCCESS;
        }
        ok = ok && g_fn.AllocateCommandBuffers(g_dev, &ci, &im.cmd) == VK_SUCCESS;
        ok = ok && g_fn.CreateFence(g_dev, &fci, nullptr, &im.fence) == VK_SUCCESS;
        ok = ok && g_fn.CreateSemaphore(g_dev, &sci, nullptr, &im.sem) == VK_SUCCESS;
        if (!ok) {
            g_chains.push_back(c);
            UnregisterSwapchain(sc);
            return false;
        }
    }
    g_chains.push_back(c);
    return true;
}

int SwapchainCount() { return (int)g_chains.size(); }

bool KnownSwapchain(VkSwapchainKHR sc) {
    for (const auto& c : g_chains) if (c.sc == sc) return true;
    return false;
}

VkFormat RegisterSwapchainLate(VkSwapchainKHR sc, std::uint32_t w, std::uint32_t h) {
    static const VkFormat order[] = { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_A2B10G10R10_UNORM_PACK32 };
    for (VkFormat f : order)
        if (RegisterSwapchain(sc, f, w, h)) return f;
    return VK_FORMAT_UNDEFINED;
}

bool BeginTarget(VkSwapchainKHR sc, std::uint32_t imageIndex, std::uint32_t* w, std::uint32_t* h) {
    g_curChain = nullptr; g_cur = nullptr;
    g_verts.clear(); g_batches.clear(); g_uploads.clear(); g_stageUsed = 0; g_active = false;
    for (auto& z : g_z) z = -1.f;
    if (!g_ready) return false;
    for (auto& c : g_chains) {
        if (c.sc != sc) continue;
        if (imageIndex >= c.images.size()) return false;
        Image& im = c.images[imageIndex];
        if (im.pending) {
            if (g_fn.WaitForFences(g_dev, 1, &im.fence, VK_TRUE, 500000000ull) != VK_SUCCESS) {
                // A fence that does not clear in half a second means the overlay submit is stuck on
                // the GPU: drop the new paths so the present chain can drain.
                if (++g_stalls == 1) Log("fence stall: disabling depth sampling, capture and per-frame recording");
                g_featDepth = false; g_featCapture = false; g_alwaysRecord = false; g_cmdHook = nullptr;
                return false;
            }
            g_fn.ResetFences(g_dev, 1, &im.fence);
            im.pending = false;
            FinishReadbacks(im);
        }
        g_curChain = &c; g_cur = &im;
        if (w) *w = c.w;
        if (h) *h = c.h;
        return true;
    }
    return false;
}

void Begin() {
    if (!g_cur) return;
    g_active = true;
    if (!g_staticUploaded) {
        static const std::uint8_t white[4] = { 255, 255, 255, 255 };
        QueueUpload(kTexWhite, white, 0, 0, 1, 1, 4, 4);
        if (g_tex[kTexAtlas].img && !g_atlasCov.empty())
            QueueUpload(kTexAtlas, g_atlasCov.data(), 0, 0, (std::uint32_t)g_atlas_w, (std::uint32_t)g_atlas_h, 1, (std::uint32_t)g_atlas_w);
        g_staticUploaded = true;
    }
}

void End() { g_active = false; }

void SetViewConst(PushConst& pc, const ViewInfo& v, const float* m);   // below, with Reproject
VkSemaphore Submit(VkQueue queue, std::uint32_t waitCount, const VkSemaphore* waits) {
    Image* im = g_cur; Swapchain* c = g_curChain;
    g_cur = nullptr; g_curChain = nullptr; g_active = false;
    if (!im || !c) return VK_NULL_HANDLE;
    ++g_frameNo;
    g_frameNoShared.store(g_frameNo, std::memory_order_relaxed);
    if (g_trialWhere.load(std::memory_order_relaxed) == 2 && (g_trialLook.load(std::memory_order_relaxed) & kLookDepth) && g_inScene.load(std::memory_order_relaxed))
        PushRect(kTexWhite, kModeDepth | kModeShowDepth, 0.f, 0.f, (float)c->w, (float)c->h, 0.f, 0.f, 0.f, 0.f, 1.f, 1.f, 1.f, 1.f, 0.f);

    const bool wantCapture = g_featCapture && g_capShare && g_capShare->magic == rtx::capture::kMagic &&
                             g_capShare->request != g_capShare->done && im->capSerial == 0 &&
                             c->w <= rtx::capture::kMaxWidth && c->h <= rtx::capture::kMaxHeight;
    bool useDepth = false;
    for (const auto& b : g_batches) if (b.mode & kModeDepth) { useDepth = true; break; }
    {
        // what the depth test is actually doing, said once and again whenever it changes
        unsigned withDepth = 0;
        for (const auto& b : g_batches) if (b.mode & kModeDepth) ++withDepth;
        const unsigned state = (DepthOn() ? 1u : 0u) | (g_depthFlags << 1) | ((unsigned)g_depthSamples << 8) | (withDepth ? 1u << 16 : 0u) |
                               (g_formats[c->res].pipe[1][0] ? 1u << 17 : 0u) | (ActorUsable() ? 1u << 18 : 0u);
        static unsigned s_state = ~0u;
        static int s_said = 0;
        if (state != s_state && s_said < 40 && !g_batches.empty()) {
            s_state = state; ++s_said;
            Log("overlay depth: test %s, flags 0x%x, a %.7g b %.7g, depth image %p samples %d, multisample pipeline %d, batches %zu of which %u depth tested",
                DepthOn() ? "on" : "OFF", (unsigned)g_depthFlags, (double)g_ref[3], (double)g_ref[4], (void*)g_depthImg, (int)g_depthSamples,
                g_formats[c->res].pipe[1][0] ? 1 : 0, g_batches.size(), withDepth, (void*)(ActorUsable() ? g_actorImg : VK_NULL_HANDLE), (int)g_actorSamples);
        }
    }
    const bool wantProbe = useDepth && g_depthSamples == VK_SAMPLE_COUNT_1_BIT && (g_depthFmt == VK_FORMAT_D32_SFLOAT) &&
                           g_ref[0] >= 0.f && g_ref[1] >= 0.f && g_ref[2] >= 0.f &&
                           (g_frameNo % 300) == 1 && !im->probePending &&
                           g_ref[0] < (float)c->w && g_ref[1] < (float)c->h;
    if (g_verts.empty() && g_inScene.load(std::memory_order_relaxed) && ++g_sceneEmptyRun > kSceneEmptyFrames) {
        // nothing to draw any more: say so, or the last markers would stay in the game's frame for good
        g_sceneSnaps[g_sceneNext].batches.clear();
        g_sceneNewest.store(g_sceneNext, std::memory_order_release);
        g_sceneNext = (g_sceneNext + 1) % kSceneSnaps;
    }
    if (g_verts.empty() && g_uploads.empty() && !wantCapture && !g_alwaysRecord) return VK_NULL_HANDLE;

    const VkDeviceSize vbytes = (VkDeviceSize)g_verts.size() * sizeof(Vertex);
    if (vbytes && !EnsureBuffer(im->vbuf, vbytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) return VK_NULL_HANDLE;
    if (vbytes) std::memcpy(im->vbuf.map, g_verts.data(), (size_t)vbytes);

    VkCommandBuffer cmd = im->cmd;
    g_fn.ResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (g_fn.BeginCommandBuffer(cmd, &bi) != VK_SUCCESS) return VK_NULL_HANDLE;
    if (g_cmdHook) g_cmdHook(cmd);

    for (const auto& u : g_uploads) {
        Texture& t = g_tex[u.tex];
        if (!t.img) continue;
        Barrier(cmd, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkBufferImageCopy rg{};
        rg.bufferOffset = u.off; rg.bufferRowLength = u.w; rg.bufferImageHeight = u.h;
        rg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        rg.imageOffset = { (std::int32_t)u.x, (std::int32_t)u.y, 0 };
        rg.imageExtent = { u.w, u.h, 1 };
        g_fn.CmdCopyBufferToImage(cmd, im->sbuf.buf, t.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
    }
    for (int i = 0; i < kTexCount; ++i) {
        Texture& t = g_tex[i];
        if (t.img && t.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && t.layout != VK_IMAGE_LAYOUT_UNDEFINED)
            Barrier(cmd, t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    }

    // The game's depth image: borrow it read-only for the overlay pass, hand it back in its own layout.
    const bool depthPass = g_featDepth && useDepth && g_depthImg && g_depthView && g_depthLayout != VK_IMAGE_LAYOUT_UNDEFINED &&
                           g_formats[c->res].pipe[g_depthSamples != VK_SAMPLE_COUNT_1_BIT ? 1 : 0][ActorMSIndex()];
    static bool s_depthLogged = false;
    if (depthPass && !s_depthLogged) { s_depthLogged = true; Log("depth pass active: image %p layout %d probe %d", (void*)g_depthImg, (int)g_depthLayout, wantProbe ? 1 : 0); }
    if (depthPass) {
        VkImageLayout cur = g_depthLayout;
        if (wantProbe && EnsureBuffer(im->probe, 32, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
            ImageBarrier(cmd, g_depthImg, DepthAspects(), cur, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            VkBufferImageCopy rg[2]{};
            std::uint32_t n = 0;
            rg[n].imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 };
            rg[n].imageOffset = { (std::int32_t)g_ref[0], (std::int32_t)c->h - 1 - (std::int32_t)g_ref[1], 0 };   // upside down, see the draw loop
            rg[n].imageExtent = { 1, 1, 1 };
            ++n;
            im->probeHas2 = g_ref[5] >= 0.f && g_ref[6] >= 0.f && g_ref[7] >= 0.f && g_ref[5] < (float)c->w && g_ref[6] < (float)c->h;
            if (im->probeHas2) {
                rg[n].bufferOffset = 16;
                rg[n].imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 };
                rg[n].imageOffset = { (std::int32_t)g_ref[5], (std::int32_t)c->h - 1 - (std::int32_t)g_ref[6], 0 };
                rg[n].imageExtent = { 1, 1, 1 };
                ++n;
            }
            g_fn.CmdCopyImageToBuffer(cmd, g_depthImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, im->probe.buf, n, rg);
            cur = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            im->probePending = true; im->probeZ = g_ref[2]; im->probeZ2 = g_ref[7]; im->probeA = g_ref[3]; im->probeB = g_ref[4];
        }
        ImageBarrier(cmd, g_depthImg, DepthAspects(), cur, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                     VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        ActorBarrierIn(cmd);
    }

    // The markers (plain colour and glyph batches) go into the game's frame when that is on and
    // working: this frame's are kept for the next RecordScene and left out of the pass below. A few
    // frames without a RecordScene that drew and they are back here, so they never just vanish.
    const bool toScene = g_inScene.load(std::memory_order_relaxed) && g_frameNo - g_sceneDrawnAt.load(std::memory_order_relaxed) < 8;
    auto forScene = [](const Batch& b) { return (b.tex == kTexWhite || b.tex == kTexAtlas) && !(b.mode & kModeTop); };
    std::uint32_t sceneCount = 0;
    for (const auto& b : g_batches) if (forScene(b)) sceneCount += b.count;
    // A frame without markers is most often one where the marker share was caught mid-write. The
    // present pass simply shows that for a frame; here the game would draw a frame without them and
    // the markers flash, so the last snapshot stays until the markers have been gone for a few frames.
    if (sceneCount) g_sceneEmptyRun = 0;
    if (g_inScene.load(std::memory_order_relaxed) && (sceneCount || ++g_sceneEmptyRun > kSceneEmptyFrames)) {
        SceneSnap& sn = g_sceneSnaps[g_sceneNext];
        sn.batches.clear();
        sn.verts.clear();
        sn.view = g_view;
        const std::uint32_t count = sceneCount;
        if (count && EnsureBuffer(sn.vbuf, (VkDeviceSize)(count + 6) * sizeof(Vertex), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) {
            const float fw = (float)c->w, fh = (float)c->h;
            const float qx[6] = { 0.f, fw, 0.f, fw, fw, 0.f }, qy[6] = { 0.f, 0.f, fh, 0.f, fh, fh };
            for (int i = 0; i < 6; ++i) static_cast<Vertex*>(sn.vbuf.map)[count + i] = { qx[i], qy[i], 0.f, 0.f, 0.f, 1.f, 1.f, 1.f, 1.f };
            sn.whole = count;
            std::uint32_t at = 0;
            for (const auto& b : g_batches) {
                if (!forScene(b)) continue;
                std::memcpy(static_cast<Vertex*>(sn.vbuf.map) + at, g_verts.data() + b.first, (size_t)b.count * sizeof(Vertex));
                sn.verts.insert(sn.verts.end(), g_verts.begin() + b.first, g_verts.begin() + b.first + b.count);
                sn.batches.push_back({ b.tex, b.mode, at, b.count });
                at += b.count;
            }
        }
        sn.w = c->w; sn.h = c->h; sn.a = g_ref[3]; sn.b = g_ref[4]; sn.depth = depthPass;
        sn.fade = (g_depthFlags & rtx::marker::kFlagOccludeHide) ? 0.0f : kOccludedAlpha;
        g_sceneNewest.store(g_sceneNext, std::memory_order_release);
        g_sceneNext = (g_sceneNext + 1) % kSceneSnaps;
    }

    if (!g_batches.empty()) {
        VkRenderPassBeginInfo rp{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
        rp.renderPass = g_formats[c->res].rp; rp.framebuffer = im->fb;
        rp.renderArea = { { 0, 0 }, { c->w, c->h } };
        g_fn.CmdBeginRenderPass(cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);
        // without the depth the shader build does not matter; the [0][0] build reads whatever is bound
        const VkPipeline pipe = depthPass ? g_formats[c->res].pipe[g_depthSamples != VK_SAMPLE_COUNT_1_BIT ? 1 : 0][ActorMSIndex()] : g_formats[c->res].pipe[0][0];
        g_fn.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        VkViewport vp{ 0.f, 0.f, (float)c->w, (float)c->h, 0.f, 1.f };
        VkRect2D sc{ { 0, 0 }, { c->w, c->h } };
        g_fn.CmdSetViewport(cmd, 0, 1, &vp);
        g_fn.CmdSetScissor(cmd, 0, 1, &sc);
        VkDeviceSize zero = 0;
        g_fn.CmdBindVertexBuffers(cmd, 0, 1, &im->vbuf.buf, &zero);
        { const VkDescriptorSet depthSets[2] = { g_depthSet, depthPass ? ActorSet() : g_depthSet };
          g_fn.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_pipeLayout, 1, 2, depthSets, 0, nullptr); }
        PushConst pc{ 2.0f / (float)c->w, 2.0f / (float)c->h, -1.0f, -1.0f, -1, 0, 1.0f / (float)c->w, 1.0f / (float)c->h, g_ref[3], g_ref[4], kOccludeHeight,
                      (g_depthFlags & rtx::marker::kFlagOccludeHide) ? 0.0f : kOccludedAlpha };
        SetViewConst(pc, g_view, g_view.m);
        const unsigned look = g_trialLook.load(std::memory_order_relaxed);
        const bool showDepth = depthPass && (look & kLookDepth) && g_trialWhere.load(std::memory_order_relaxed) == 2;
        for (const auto& b : g_batches) {
            if (toScene && forScene(b)) continue;
            Texture& t = g_tex[b.tex];
            if (!t.img || t.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) continue;
            int mode = b.mode;
            if (!depthPass) mode &= ~(kModeDepth | kModeReversed);
            // the game draws its whole frame upside down and turns it over on the way to the screen:
            // seen from here, the scene depth is upside down
            if (!(look & kLookDepthTurned)) mode |= kModeFlipped;
            if (look & kLookGap) mode |= kModeShowGap;
            if ((mode & kModeShowDepth) && !showDepth) continue;
            if (pc.mode != mode) {
                pc.mode = mode;
                g_fn.CmdPushConstants(cmd, g_pipeLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
            }
            g_fn.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_pipeLayout, 0, 1, &t.set, 0, nullptr);
            g_fn.CmdDraw(cmd, b.count, 1, b.first, 0);
        }
        g_fn.CmdEndRenderPass(cmd);
    }

    if (depthPass) {
        ImageBarrier(cmd, g_depthImg, DepthAspects(), VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, g_depthLayout,
                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                     VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        ActorBarrierOut(cmd);
    }

    if (wantCapture && EnsureBuffer(im->cap, (VkDeviceSize)c->w * c->h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
        ImageBarrier(cmd, im->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                     VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        VkBufferImageCopy rg{};
        rg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        rg.imageExtent = { c->w, c->h, 1 };
        g_fn.CmdCopyImageToBuffer(cmd, im->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, im->cap.buf, 1, &rg);
        ImageBarrier(cmd, im->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                     VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                     VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
        im->capSerial = g_capShare->request; im->capW = c->w; im->capH = c->h;
        g_capShare->format = (std::uint32_t)c->fmt;
    }

    if (g_fn.EndCommandBuffer(cmd) != VK_SUCCESS) return VK_NULL_HANDLE;
    std::snprintf(g_lastSubmit, sizeof(g_lastSubmit), "frame %u: %zu verts %zu batches %zu uploads depth %d probe %d capture %d waits %u swapchain %ux%u",
                  g_frameNo, g_verts.size(), g_batches.size(), g_uploads.size(), depthPass ? 1 : 0, (depthPass && wantProbe) ? 1 : 0, wantCapture ? 1 : 0, waitCount, c->w, c->h);

    VkPipelineStageFlags stages[32];
    if (waitCount > 32) waitCount = 32;
    for (std::uint32_t i = 0; i < waitCount; ++i) stages[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.waitSemaphoreCount = waitCount; si.pWaitSemaphores = waits; si.pWaitDstStageMask = stages;
    si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = 1; si.pSignalSemaphores = &im->sem;
    if (g_fn.QueueSubmit(queue, 1, &si, im->fence) != VK_SUCCESS) return VK_NULL_HANDLE;
    im->pending = true;
    return im->sem;
}

void SetTopLayer(bool on) { g_topLayer = on; }
void SetInScene(bool on) { g_inScene.store(on, std::memory_order_relaxed); }
void SetViewInfo(const float* m16, std::uint64_t addr, const std::int32_t* gv, int cw, int ch) {
    std::memcpy(g_view.m, m16, sizeof(g_view.m)); g_view.addr = addr;
    for (int i = 0; i < 4; ++i) g_view.vp[i] = (float)gv[i];
    g_view.cw = cw; g_view.ch = ch;
}

// on its own: a guarded read may not share a function with objects that need unwinding
bool ReadGameMatrix(std::uint64_t addr, float* out) {
    __try { std::memcpy(out, reinterpret_cast<const void*>(addr), 16 * sizeof(float)); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    for (int i = 0; i < 16; ++i) if (!std::isfinite(out[i])) return false;
    return true;
}

// Clip position = P * (x, y, z, 1), in the order the launcher projects with.
void ProjRows(const float* m, double P[4][4]) {
    const int col[4] = { 0, 8, 4, 12 };                       // x, y, z, 1
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) P[r][c] = (double)m[col[c] + r];
}
bool Invert4(const double a[4][4], double inv[4][4]) {
    double w[4][8];
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 8; ++c) w[r][c] = c < 4 ? a[r][c] : (c - 4 == r ? 1.0 : 0.0);
    for (int i = 0; i < 4; ++i) {
        int piv = i;
        for (int r = i + 1; r < 4; ++r) if (std::fabs(w[r][i]) > std::fabs(w[piv][i])) piv = r;
        if (std::fabs(w[piv][i]) < 1e-300) return false;
        if (piv != i) for (int c = 0; c < 8; ++c) std::swap(w[i][c], w[piv][c]);
        const double d = w[i][i];
        for (int c = 0; c < 8; ++c) w[i][c] /= d;
        for (int r = 0; r < 4; ++r) if (r != i) { const double f = w[r][i]; if (f != 0.0) for (int c = 0; c < 8; ++c) w[r][c] -= f * w[i][c]; }
    }
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) inv[r][c] = w[r][c + 4];
    return true;
}

// The markers were projected by the launcher with the camera of a frame or more ago. Drawn as
// they are, they trail behind a moving camera, and their depths belong to that older view: while
// the camera turns or zooms, whole stretches of ground compare as nearer than the markers on them
// and those markers drop out. Here every vertex that carries a depth goes back to the world through
// the matrix it was projected with and out again through the one the game holds right now.
// Returns the buffer to draw from: `out` filled, or the snapshot's own when there is nothing to do.
// The view for the shader: where the game view sits, and the row of the inverse view that gives
// world height from a clip position. `m` is the matrix the depth being tested was rendered with.
void SetViewConst(PushConst& pc, const ViewInfo& v, const float* m) {
    for (int i = 0; i < 4; ++i) { pc.view[i] = v.vp[i]; pc.up[i] = pc.east[i] = pc.north[i] = 0.f; }
    if (!m || v.vp[2] < 8.f || v.vp[3] < 8.f) return;
    double P[4][4], Pi[4][4];
    ProjRows(m, P);
    if (!Invert4(P, Pi)) return;
    for (int r = 0; r < 3; ++r) for (int i = 0; i < 4; ++i) if (!std::isfinite(Pi[r][i])) return;
    // rows of the inverse: 0 = world x, 1 = world y (north), 2 = world z (height), in the launcher's order
    for (int i = 0; i < 4; ++i) { pc.east[i] = (float)Pi[0][i]; pc.north[i] = (float)Pi[1][i]; pc.up[i] = (float)Pi[2][i]; }
}

// The camera a draw reprojects to: the game's matrix read at the time, unless the caller hands one in
// (the interface pass hands in the camera its frame's scene was drawn with, see SceneBegins).
thread_local const float* t_reprojectWith = nullptr;

// What the reprojection did, per draw, for the log: a draw left on the launcher's camera lags the
// game's frame, and while the camera zooms in that puts every marker behind the ground.
enum { kRpMoved, kRpSame, kRpNoView, kRpSize, kRpUnread, kRpSingular, kRpCount };
std::atomic<unsigned> g_rpTally[kRpCount];
void RpTally(int what) {
    g_rpTally[what].fetch_add(1, std::memory_order_relaxed);
    unsigned total = 0;
    for (int i = 0; i < kRpCount; ++i) total += g_rpTally[i].load(std::memory_order_relaxed);
    if (total < 3600) return;
    unsigned n[kRpCount];
    for (int i = 0; i < kRpCount; ++i) n[i] = g_rpTally[i].exchange(0);
    Log("reproject: last %u draws: %u moved to the frame's camera, %u camera unchanged, left on the launcher's camera: %u no view, %u view outside the target, %u matrix unreadable, %u singular",
        n[kRpMoved] + n[kRpSame] + n[kRpNoView] + n[kRpSize] + n[kRpUnread] + n[kRpSingular],
        n[kRpMoved], n[kRpSame], n[kRpNoView], n[kRpSize], n[kRpUnread], n[kRpSingular]);
}

const Buffer* Reproject(const SceneSnap& sn, const float** usedMatrix) {
    *usedMatrix = sn.view.addr ? sn.view.m : nullptr;
    const ViewInfo& v = sn.view;
    if (!v.addr || sn.b == 0.f || sn.verts.empty() || v.vp[2] < 8.f || v.vp[3] < 8.f) { RpTally(kRpNoView); return &sn.vbuf; }
    // The points are game-view pixels, the same in the launcher's frame and in the target, so the view
    // only has to lie inside the target. The two sizes need not agree: the launcher's frame can be
    // taller than the game's swapchain (1667x664 against 1667x644 seen live).
    if (v.vp[0] < 0.f || v.vp[1] < 0.f || v.vp[0] + v.vp[2] > (float)sn.w + 1.f || v.vp[1] + v.vp[3] > (float)sn.h + 1.f) {
        static std::atomic<bool> s_said{ false };
        if (!s_said.exchange(true))
            Log("reproject: game view %.0f,%.0f %.0fx%.0f is not inside the target %ux%u (launcher frame %dx%d): markers stay on the launcher's camera",
                (double)v.vp[0], (double)v.vp[1], (double)v.vp[2], (double)v.vp[3], sn.w, sn.h, v.cw, v.ch);
        RpTally(kRpSize);
        return &sn.vbuf;
    }
    float now[16];
    if (t_reprojectWith) std::memcpy(now, t_reprojectWith, sizeof(now));
    else if (!ReadGameMatrix(v.addr, now)) { RpTally(kRpUnread); return &sn.vbuf; }
    static thread_local float s_now[16];
    std::memcpy(s_now, now, sizeof(now)); *usedMatrix = s_now;
    if (std::memcmp(now, v.m, sizeof(now)) == 0) { RpTally(kRpSame); return &sn.vbuf; }   // the camera has not moved since
    double Po[4][4], Pn[4][4], Pi[4][4], R[4][4];
    ProjRows(v.m, Po); ProjRows(now, Pn);
    if (!Invert4(Po, Pi)) { RpTally(kRpSingular); return &sn.vbuf; }
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) { double s = 0; for (int k = 0; k < 4; ++k) s += Pn[r][k] * Pi[k][c]; R[r][c] = s; }
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) if (!std::isfinite(R[r][c])) { RpTally(kRpSingular); return &sn.vbuf; }

    std::unique_lock<std::mutex> lk(g_drawMu);
    Buffer& out = g_drawBufs[g_drawNext];
    const VkDeviceSize need = (VkDeviceSize)(sn.verts.size() + 6) * sizeof(Vertex);
    if (out.size < need) {
        // a frame in flight may still read the old one: it is kept until shutdown, and the new one has room to spare
        if (out.buf && g_drawRetired.size() < 64) { g_drawRetired.push_back(out); out = Buffer{}; }
        if (!EnsureBuffer(out, need * 2, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) return &sn.vbuf;
    }
    g_drawNext = (g_drawNext + 1) % kDrawBufs;
    lk.unlock();
    RpTally(kRpMoved);
    Vertex* dst = static_cast<Vertex*>(out.map);
    const double cx = v.vp[2] / 2.0, cy = v.vp[3] / 2.0, vx = v.vp[0], vy = v.vp[1];
    const double a = sn.a, b = sn.b;
    const size_t n = sn.verts.size();
    for (size_t t = 0; t + 2 < n + 0 && t + 3 <= n; t += 3) {
        Vertex tri[3] = { sn.verts[t], sn.verts[t + 1], sn.verts[t + 2] };
        bool ok = tri[0].z >= 0.f && tri[1].z >= 0.f && tri[2].z >= 0.f;      // all three know where they are in the world
        for (int k = 0; ok && k < 3; ++k) {
            const double q = (double)tri[k].z + a;
            if (std::fabs(q) < 1e-12) { ok = false; break; }
            const double w = b / q;
            if (!(w > 1.0)) { ok = false; break; }
            const double nx = ((double)tri[k].x - cx - vx) / (cx - 2.0), ny = ((double)tri[k].y - cy - vy) / (1.0 - cy);
            const double c0 = nx * w, c1 = ny * w, c2 = (double)tri[k].z * w, c3 = w;
            const double o0 = R[0][0] * c0 + R[0][1] * c1 + R[0][2] * c2 + R[0][3] * c3;
            const double o1 = R[1][0] * c0 + R[1][1] * c1 + R[1][2] * c2 + R[1][3] * c3;
            const double o2 = R[2][0] * c0 + R[2][1] * c1 + R[2][2] * c2 + R[2][3] * c3;
            const double o3 = R[3][0] * c0 + R[3][1] * c1 + R[3][2] * c2 + R[3][3] * c3;
            if (!(o3 > 1.0)) { tri[0].a = tri[1].a = tri[2].a = 0.f; tri[0].r = tri[0].g = tri[0].b = 0.f; tri[1] = tri[2] = tri[0]; break; }   // now behind the camera: not drawn
            const double mx = o0 / o3, my = o1 / o3;
            tri[k].x = (float)(mx * cx - mx * 2.0 + cx + vx);
            tri[k].y = (float)(-(my * cy) + my + cy + vy);
            tri[k].z = (float)(o2 / o3);
        }
        if (!ok) { tri[0] = sn.verts[t]; tri[1] = sn.verts[t + 1]; tri[2] = sn.verts[t + 2]; }
        dst[t] = tri[0]; dst[t + 1] = tri[1]; dst[t + 2] = tri[2];
    }
    for (size_t t = n - n % 3; t < n; ++t) dst[t] = sn.verts[t];
    std::memcpy(dst + n, static_cast<const Vertex*>(sn.vbuf.map) + sn.whole, 6 * sizeof(Vertex));
    return &out;
}
void SetTrial(int where, unsigned look) { g_trialWhere.store(where, std::memory_order_relaxed); g_trialLook.store(look, std::memory_order_relaxed); }

// What RecordScene and RecordInPass share: the newest snapshot, drawn with whatever pipeline is bound.
std::uint32_t DrawSnap(VkCommandBuffer cmd, const SceneSnap& sn, std::uint32_t w, std::uint32_t h, bool depth, bool flipped, int extraMode, bool showDepth) {
    VkViewport vp{ 0.f, 0.f, (float)w, (float)h, 0.f, 1.f };
    VkRect2D sc{ { 0, 0 }, { w, h } };
    g_fn.CmdSetViewport(cmd, 0, 1, &vp);
    g_fn.CmdSetScissor(cmd, 0, 1, &sc);
    VkDeviceSize zero = 0;
    const float* used = nullptr;
    const Buffer* from = Reproject(sn, &used);
    g_fn.CmdBindVertexBuffers(cmd, 0, 1, &from->buf, &zero);
    { const VkDescriptorSet depthSets[2] = { g_depthSet, depth ? ActorSet() : g_depthSet };
      g_fn.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_pipeLayout, 1, 2, depthSets, 0, nullptr); }
    // a target that is upside down on the way to the screen: y runs the other way
    PushConst pc{ 2.0f / (float)w, (flipped ? -2.0f : 2.0f) / (float)h, -1.0f, flipped ? 1.0f : -1.0f, -1, 0,
                  1.0f / (float)w, 1.0f / (float)h, sn.a, sn.b, kOccludeHeight, sn.fade };
    SetViewConst(pc, sn.view, used);
    std::uint32_t drawn = 0;
    if (showDepth && depth && g_tex[kTexWhite].img && g_tex[kTexWhite].layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        pc.mode = kModeShowDepth | extraMode;
        g_fn.CmdPushConstants(cmd, g_pipeLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
        g_fn.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_pipeLayout, 0, 1, &g_tex[kTexWhite].set, 0, nullptr);
        g_fn.CmdDraw(cmd, 6, 1, sn.whole, 0);
        pc.mode = -1;
    }
    for (const auto& b : sn.batches) {
        const Texture& t = g_tex[b.tex];
        if (!t.img || t.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) continue;
        int mode = b.mode;
        if (!depth) mode &= ~(kModeDepth | kModeReversed);
        mode |= extraMode;
        if (pc.mode != mode) {
            pc.mode = mode;
            g_fn.CmdPushConstants(cmd, g_pipeLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
        }
        g_fn.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_pipeLayout, 0, 1, &t.set, 0, nullptr);
        g_fn.CmdDraw(cmd, b.count, 1, b.first, 0);
        drawn += b.count;
    }
    return drawn;
}

bool RecordScene(VkCommandBuffer cmd, VkRenderPass rp, VkFramebuffer fb, std::uint32_t w, std::uint32_t h, unsigned look) {
    if (!g_ready || !g_inScene.load(std::memory_order_relaxed)) return false;
    const int newest = g_sceneNewest.load(std::memory_order_acquire);
    if (newest < 0) return false;
    const SceneSnap& sn = g_sceneSnaps[newest];
    if (sn.batches.empty() || !sn.vbuf.buf || sn.w != w || sn.h != h) return false;
    const std::size_t res = ResForFormat(VK_FORMAT_R16G16B16A16_SFLOAT);
    if (res == SIZE_MAX) return false;
    const int sm = g_depthSamples != VK_SAMPLE_COUNT_1_BIT ? 1 : 0, am = ActorMSIndex();
    const bool depth = sn.depth && g_depthImg && g_depthView && g_depthLayout != VK_IMAGE_LAYOUT_UNDEFINED && g_formats[res].pipe[sm][am];
    const bool ms = depth && sm;

    // the game's depth image, read only for the length of our pass and handed back as it was
    if (depth)
        ImageBarrier(cmd, g_depthImg, DepthAspects(), g_depthLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                     VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    if (depth) ActorBarrierIn(cmd);
    VkRenderPassBeginInfo bi{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    bi.renderPass = rp; bi.framebuffer = fb; bi.renderArea = { { 0, 0 }, { w, h } };
    g_fn.CmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
    g_fn.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, depth ? g_formats[res].pipe[sm][am] : g_formats[res].pipe[0][0]);
    // the finished scene image: upside down on the way to the screen, and linear light
    const bool flipped = (look & kLookTurned) == 0;
    const std::uint32_t drawn = DrawSnap(cmd, sn, w, h, depth, flipped, ((look & kLookDepthTurned) ? kModeFlipped : 0) | kModeLinear, (look & kLookDepth) != 0);
    g_fn.CmdEndRenderPass(cmd);
    if (depth) {
        ImageBarrier(cmd, g_depthImg, DepthAspects(), VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, g_depthLayout,
                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                     VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        ActorBarrierOut(cmd);
    }
    if (!drawn) return false;
    g_sceneDrawnAt.store(g_frameNoShared.load(std::memory_order_relaxed), std::memory_order_relaxed);
    static bool s_said = false;
    if (!s_said) { s_said = true; Log("in scene: %u vertices drawn into the game's frame %ux%u, depth %d (multisampled %d)", drawn, w, h, depth ? 1 : 0, ms ? 1 : 0); }
    return true;
}

// The in frame pipelines, for a render pass of the game's that has a depth attachment. Same layout
// and vertex format as at present time; depth is neither tested nor written, the shader does the
// comparison against the scene depth itself.
const GamePassPipes* PipesForGamePass(VkRenderPass rp) {
    std::lock_guard<std::mutex> lk(g_gamePipesMu);
    for (const auto& g : g_gamePipes) if (g.rp == rp) return g.pipe[0][0] ? &g : nullptr;
    if (!g_frag[0][0] || g_gamePipes.size() >= 8) return nullptr;
    VkPipelineShaderStageCreateInfo st[2]{};
    st[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = g_vert; st[0].pName = "main";
    st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = g_frag[0][0]; st[1].pName = "main";
    VkVertexInputBindingDescription bind{ 0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription attr[4] = {
        { 0, 0, VK_FORMAT_R32G32_SFLOAT, 0 }, { 1, 0, VK_FORMAT_R32G32_SFLOAT, 12 },
        { 2, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 20 }, { 3, 0, VK_FORMAT_R32_SFLOAT, 8 },
    };
    VkPipelineVertexInputStateCreateInfo vin{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    vin.vertexBindingDescriptionCount = 1; vin.pVertexBindingDescriptions = &bind;
    vin.vertexAttributeDescriptionCount = 4; vin.pVertexAttributeDescriptions = attr;
    VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vp.viewportCount = 1; vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE; rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo dss{ VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };   // all off
    VkPipelineColorBlendAttachmentState ba{};
    ba.blendEnable = VK_TRUE;
    ba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE; ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; ba.colorBlendOp = VK_BLEND_OP_ADD;
    ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE; ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; ba.alphaBlendOp = VK_BLEND_OP_ADD;
    ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = 1; cb.pAttachments = &ba;
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo ds{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    ds.dynamicStateCount = 2; ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo pi{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    pi.stageCount = 2; pi.pStages = st; pi.pVertexInputState = &vin; pi.pInputAssemblyState = &ia;
    pi.pViewportState = &vp; pi.pRasterizationState = &rs; pi.pMultisampleState = &ms; pi.pDepthStencilState = &dss;
    pi.pColorBlendState = &cb; pi.pDynamicState = &ds; pi.layout = g_pipeLayout; pi.renderPass = rp; pi.subpass = 0;
    GamePassPipes g{ rp, {} };
    for (int sm = 0; sm < 2; ++sm) for (int am = 0; am < 2; ++am) {
        if (!g_frag[sm][am]) continue;
        st[1].module = g_frag[sm][am];
        if (g_fn.CreateGraphicsPipelines(g_dev, VK_NULL_HANDLE, 1, &pi, nullptr, &g.pipe[sm][am]) != VK_SUCCESS) g.pipe[sm][am] = VK_NULL_HANDLE;
    }
    g_gamePipes.push_back(g);                                       // a refusal is remembered too: not tried again every frame
    Log("in pass: pipelines for the game's interface pass: %s", g.pipe[0][0] ? "ok" : "REFUSED");
    return g.pipe[0][0] ? &g_gamePipes.back() : nullptr;
}

// The camera each frame's world is drawn with, taken when the game begins that frame's scene pass,
// with the snapshot that was newest then. The interface pass that follows draws the frame's markers
// from the same two and tests them against the depth that scene pass leaves. The game records a
// frame's interface after its scene, but our present (which may publish a new snapshot) can land in
// between, and while the camera moves the matrix in memory changes between the two recordings.
std::mutex g_camMu;
float g_camMatrix[16];
bool g_camOk = false;
int g_camSnap = -1;
std::uint64_t g_camSeq = 0, g_camUsedSeq = 0;
std::atomic<unsigned> g_statOwnCamera{ 0 }, g_statLateCamera{ 0 }, g_statNoDepth{ 0 };

void SceneBegins() {
    if (!g_ready || !g_inScene.load(std::memory_order_relaxed)) return;
    const int newest = g_sceneNewest.load(std::memory_order_acquire);
    if (newest < 0) return;
    const SceneSnap& sn = g_sceneSnaps[newest];
    float m[16];
    const bool ok = sn.view.addr && ReadGameMatrix(sn.view.addr, m);
    std::lock_guard<std::mutex> lk(g_camMu);
    g_camOk = ok;
    if (ok) std::memcpy(g_camMatrix, m, sizeof(g_camMatrix));
    g_camSnap = newest;
    ++g_camSeq;
}

bool SceneDepthBorrow(VkCommandBuffer cmd, VkImage passDepth) {
    if (!g_ready || !g_inScene.load(std::memory_order_relaxed)) return false;
    if (!g_featDepth || !g_depthImg || !g_depthView || g_depthLayout == VK_IMAGE_LAYOUT_UNDEFINED) return false;
    if (g_depthImg == passDepth || g_actorImg == passDepth) return false;   // an image cannot be sampled by the pass that writes it
    ImageBarrier(cmd, g_depthImg, DepthAspects(), g_depthLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    ActorBarrierIn(cmd);
    return true;
}

void SceneDepthReturn(VkCommandBuffer cmd) {
    if (!g_depthImg || g_depthLayout == VK_IMAGE_LAYOUT_UNDEFINED) return;
    ImageBarrier(cmd, g_depthImg, DepthAspects(), VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, g_depthLayout,
                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    ActorBarrierOut(cmd);
}

bool RecordInPass(VkCommandBuffer cmd, VkRenderPass gameRp, std::uint32_t w, std::uint32_t h, bool depthBorrowed, unsigned look) {
    if (!g_ready || !g_inScene.load(std::memory_order_relaxed)) return false;
    int snap = g_sceneNewest.load(std::memory_order_acquire);
    // A scene pass begun since the last interface draw is this frame's: its camera and snapshot.
    bool own = false, camOk = false;
    float cam[16];
    {
        std::lock_guard<std::mutex> lk(g_camMu);
        if (g_camSeq != g_camUsedSeq && g_camSnap >= 0) {
            own = true;
            snap = g_camSnap;
            camOk = g_camOk;
            if (camOk) std::memcpy(cam, g_camMatrix, sizeof(cam));
            g_camUsedSeq = g_camSeq;
        }
    }
    if (snap < 0) return false;
    const SceneSnap& sn = g_sceneSnaps[snap];
    if (sn.batches.empty() || !sn.vbuf.buf || sn.w != w || sn.h != h) return false;
    const GamePassPipes* gp = PipesForGamePass(gameRp);
    if (!gp) return false;
    // What is in front is read from the game's own depth images, scenery and characters, never written.
    const int sm = g_depthSamples != VK_SAMPLE_COUNT_1_BIT ? 1 : 0, am = ActorMSIndex();
    const bool depth = depthBorrowed && sn.depth && gp->pipe[sm][am];
    (own ? g_statOwnCamera : g_statLateCamera).fetch_add(1, std::memory_order_relaxed);
    if (sn.depth && !depth) g_statNoDepth.fetch_add(1, std::memory_order_relaxed);
    if (g_statOwnCamera.load(std::memory_order_relaxed) + g_statLateCamera.load(std::memory_order_relaxed) >= 1800) {
        const unsigned oc = g_statOwnCamera.exchange(0), lc = g_statLateCamera.exchange(0), nd = g_statNoDepth.exchange(0);
        Log("in pass: last %u interface draws, %u with their frame's camera, %u with the camera at draw time (no scene pass since the last), %u without the scene depth", oc + lc, oc, lc, nd);
    }
    t_reprojectWith = (own && camOk) ? cam : nullptr;
    const bool ms = depth && sm;
    g_fn.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, depth ? gp->pipe[sm][am] : gp->pipe[0][0]);
    // that target too is upside down on the way to the screen, the same way up as the scene depth
    const bool flipped = (look & kLookTurned) == 0;
    const std::uint32_t drawn = DrawSnap(cmd, sn, w, h, depth, flipped, ((look & kLookDepthTurned) ? kModeFlipped : 0) | ((look & kLookGap) ? kModeShowGap : 0), (look & kLookDepth) != 0);
    t_reprojectWith = nullptr;
    if (!drawn) return false;
    g_sceneDrawnAt.store(g_frameNoShared.load(std::memory_order_relaxed), std::memory_order_relaxed);
    static bool s_said = false;
    if (!s_said) { s_said = true; Log("in pass: %u vertices drawn inside the game's frame %ux%u, depth %d (multisampled %d)", drawn, w, h, depth ? 1 : 0, ms ? 1 : 0); }
    return true;
}

void Shutdown() {
    if (g_dev && g_fn.DeviceWaitIdle) g_fn.DeviceWaitIdle(g_dev);
    while (!g_chains.empty()) UnregisterSwapchain(g_chains.back().sc);
    if (g_depthView) { g_fn.DestroyImageView(g_dev, g_depthView, nullptr); g_depthView = VK_NULL_HANDLE; }
    g_depthImg = VK_NULL_HANDLE; g_depthFmt = VK_FORMAT_UNDEFINED; g_depthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    for (auto& t : g_tex) DestroyTexture(t);
    for (auto& d : g_drawBufs) DestroyBuffer(d);
    for (auto& d : g_drawRetired) DestroyBuffer(d);
    g_drawRetired.clear();
    {
        std::lock_guard<std::mutex> lk(g_gamePipesMu);
        for (auto& g : g_gamePipes) for (auto& row : g.pipe) for (auto& p : row) if (p) g_fn.DestroyPipeline(g_dev, p, nullptr);
        g_gamePipes.clear();
    }
    for (auto& r : g_formats) {
        for (auto& row : r.pipe) for (auto& p : row) if (p) g_fn.DestroyPipeline(g_dev, p, nullptr);
        if (r.rp)   g_fn.DestroyRenderPass(g_dev, r.rp, nullptr);
    }
    g_formats.clear();
    if (g_vert)         g_fn.DestroyShaderModule(g_dev, g_vert, nullptr);
    for (auto& row : g_frag) for (auto& f : row) { if (f) g_fn.DestroyShaderModule(g_dev, f, nullptr); f = VK_NULL_HANDLE; }
    g_sceneNewest.store(-1);
    for (auto& sn : g_sceneSnaps) { DestroyBuffer(sn.vbuf); sn.batches.clear(); }
    if (g_sampler)      g_fn.DestroySampler(g_dev, g_sampler, nullptr);
    if (g_depthSampler) g_fn.DestroySampler(g_dev, g_depthSampler, nullptr);
    if (g_descPool)     g_fn.DestroyDescriptorPool(g_dev, g_descPool, nullptr);
    if (g_pipeLayout)   g_fn.DestroyPipelineLayout(g_dev, g_pipeLayout, nullptr);
    if (g_setLayout)    g_fn.DestroyDescriptorSetLayout(g_dev, g_setLayout, nullptr);
    if (g_pool)         g_fn.DestroyCommandPool(g_dev, g_pool, nullptr);
    g_vert = VK_NULL_HANDLE; g_sampler = g_depthSampler = VK_NULL_HANDLE; g_descPool = VK_NULL_HANDLE;
    g_pipeLayout = VK_NULL_HANDLE; g_setLayout = VK_NULL_HANDLE; g_pool = VK_NULL_HANDLE; g_depthSet = VK_NULL_HANDLE;
    for (auto& t : g_tex) t.set = VK_NULL_HANDLE;
    g_dev = VK_NULL_HANDLE; g_ready = false; g_staticUploaded = false;
    g_cur = nullptr; g_curChain = nullptr; g_active = false;
}

void DrawSolidRect(int x, int y, int w, int h, float r, float g, float b, float a, int fb_w, int fb_h) {
    if (!Drawing() || fb_w <= 0 || fb_h <= 0 || w <= 0 || h <= 0) return;
    PushRect(kTexWhite, DrawMode(0), (float)x, (float)y, (float)(x + w), (float)(y + h), 0.5f, 0.5f, 0.5f, 0.5f, r, g, b, a, g_z[0]);
}

void DrawLine(float x0, float y0, float x1, float y1, float thickness,
              float r, float g, float b, float a, int fb_w, int fb_h) {
    if (!Drawing() || fb_w <= 0 || fb_h <= 0) return;
    float dx = x1 - x0, dy = y1 - y0;
    float len = std::sqrt(dx * dx + dy * dy);
    if (len < 0.001f) return;
    if (thickness < 1.0f) thickness = 1.0f;
    // A pixel wider on each side than the line: the shader fades that rim by how much of each pixel
    // the line covers. A bare quad this thin is drawn without any smoothing and comes out in steps,
    // and broken where it slips between pixel centres.
    const float half = thickness * 0.5f, reach = half + 1.0f;
    float hx = (-dy / len) * reach;
    float hy = ( dx / len) * reach;
    const float px[4] = { x0 + hx, x1 + hx, x0 - hx, x1 - hx };
    const float py[4] = { y0 + hy, y1 + hy, y0 - hy, y1 - hy };
    const float pz[4] = { g_z[0], g_z[1], g_z[0], g_z[1] };
    const float across[4] = { reach, reach, -reach, -reach };
    const float width[4]  = { half, half, half, half };
    PushQuad(kTexWhite, DrawMode(0) | kModeLine, px, py, pz, across, width, r, g, b, a);
}

void DrawFillQuad(float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3,
                  float r, float g, float b, float a, int fb_w, int fb_h) {
    if (!Drawing() || fb_w <= 0 || fb_h <= 0) return;
    const float px[4] = { x0, x1, x3, x2 };
    const float py[4] = { y0, y1, y3, y2 };
    const float pz[4] = { g_z[0], g_z[1], g_z[3], g_z[2] };
    const float uv[4] = { 0.5f, 0.5f, 0.5f, 0.5f };
    PushQuad(kTexWhite, DrawMode(0), px, py, pz, uv, uv, r, g, b, a);
}

void DrawGlyph(int cell, float x, float y, float w, float h,
               float r, float g, float b, float a, int fb_w, int fb_h) {
    if (!Drawing() || fb_w <= 0 || fb_h <= 0 || w <= 0.0f || h <= 0.0f || g_atlas_w <= 0) return;
    const int count = rtx::marker::kGlyphLast - rtx::marker::kGlyphFirst + 1;
    if (cell < 0 || cell >= count) return;
    const int cols = rtx::marker::kGlyphCols;
    const int cw = rtx::marker::kGlyphCellW, chh = rtx::marker::kGlyphCellH;
    int col = cell % cols, row = cell / cols;
    float u0 = (float)(col * cw)        / (float)g_atlas_w;
    float v0 = (float)(row * chh)       / (float)g_atlas_h;
    float u1 = (float)(col * cw + cw)   / (float)g_atlas_w;
    float v1 = (float)(row * chh + chh) / (float)g_atlas_h;
    PushRect(kTexAtlas, DrawMode(0), x, y, x + w, y + h, u0, v0, u1, v1, r, g, b, a, g_z[0]);
}

void DrawLabel(const char* s, float cx, float cy, float text_px,
               float ar, float ag, float ab, float aa, int fb_w, int fb_h) {
    if (!Drawing() || !s || !*s || fb_w <= 0 || fb_h <= 0 || g_atlas_w <= 0) return;
    const int chh = rtx::marker::kGlyphCellH;
    if (text_px < 6.0f)  text_px = 6.0f;
    if (text_px > 40.0f) text_px = 40.0f;
    const float fontPx = (float)(chh - 13);
    const float scale  = text_px / fontPx;
    const float cellH  = (float)chh * scale;
    const float track  = 0.6f * scale;
    const float z = g_z[0];

    const char* lstart[4]; int llen[4]; int nl = 0;
    const char* st = s;
    for (const char* p = s;; ++p) {
        if (*p == '\n' || *p == '\0') {
            if (p > st && nl < 4) { lstart[nl] = st; llen[nl] = (int)(p - st); ++nl; }
            if (*p == '\0') break;
            st = p + 1;
        }
    }
    if (!nl) return;
    float lw[4] = {}; float maxW = 0.0f; bool any = false;
    for (int li = 0; li < nl; ++li) {
        float tw = RunWidth(lstart[li], llen[li], scale, track);
        if (tw >= 0.0f) any = true; else tw = 0.0f;
        lw[li] = tw;
        if (tw > maxW) maxW = tw;
    }
    if (!any) return;

    const float padX = 8.0f, padY = 5.0f;
    const float lineH = cellH * 0.92f;
    const float pillW = maxW + padX * 2.0f;
    const float pillH = cellH * 0.78f + lineH * (float)(nl - 1) + padY * 2.0f;
    const float pillX = cx - pillW * 0.5f;
    const float pillY = cy - pillH * 0.5f;
    const float rad   = 5.0f;
    RoundFill(pillX, pillY + 2.0f, pillW, pillH, rad, 0.0f, 0.0f, 0.0f, 0.45f, z);
    RoundFill(pillX - 1.0f, pillY - 1.0f, pillW + 2.0f, pillH + 2.0f, rad + 1.0f, ar, ag, ab, aa, z);
    RoundFill(pillX, pillY, pillW, pillH, rad, 0.043f, 0.051f, 0.071f, 0.90f, z);

    float yc = pillY + padY + cellH * 0.39f;
    for (int li = 0; li < nl; ++li) {
        GlyphRun(lstart[li], llen[li], cx - lw[li] * 0.5f, yc - cellH * 0.5f, scale, cellH, track,
                 0.910f, 0.929f, 0.957f, 1.0f, z);
        yc += lineH;
    }
}

void DrawPlainText(const char* s, float x, float y, float text_px, int align,
                   float r, float g, float b, float a, int fb_w, int fb_h) {
    if (!Drawing() || !s || !*s || fb_w <= 0 || fb_h <= 0 || g_atlas_w <= 0) return;
    const int chh = rtx::marker::kGlyphCellH;
    if (text_px < 6.0f)  text_px = 6.0f;
    if (text_px > 40.0f) text_px = 40.0f;
    const float fontPx = (float)(chh - 13);
    const float scale  = text_px / fontPx;
    const float cellH  = (float)chh * scale;
    const float track  = 0.6f * scale;
    int len = 0;
    while (s[len] && s[len] != '\n') ++len;
    float tw = RunWidth(s, len, scale, track);
    if (tw < 0.0f) return;
    float penX = (align == 1) ? x - tw * 0.5f : (align == 2) ? x - tw : x;
    GlyphRun(s, len, penX, y - cellH * 0.5f, scale, cellH, track, r, g, b, a, g_z[0]);
}

void DrawRoundRect(float x, float y, float w, float h, float rad,
                   float r, float g, float b, float a, int fb_w, int fb_h) {
    if (!Drawing() || fb_w <= 0 || fb_h <= 0) return;
    RoundFill(x, y, w, h, rad, r, g, b, a, g_z[0]);
}

void UploadUiLayer(const void* bgra, int w, int h, int stride, int dx, int dy, int dw, int dh) {
    if (!Drawing() || !bgra || w <= 0 || h <= 0) return;
    if (stride <= 0) stride = w * 4;
    Texture& t = g_tex[kTexUi];
    if (!t.img || t.w != (std::uint32_t)w || t.h != (std::uint32_t)h) {
        WaitAll();
        if (!CreateTexture(t, VK_FORMAT_B8G8R8A8_UNORM, (std::uint32_t)w, (std::uint32_t)h, false)) return;
        dx = 0; dy = 0; dw = w; dh = h;
    }
    // the rectangle comes from the launcher's share: anything outside the layer uploads the whole layer, and
    // with every part held to the layer's own size the sums below cannot overflow
    if (dx < 0 || dy < 0 || dx >= w || dy >= h || dw <= 0 || dh <= 0 || dw > w || dh > h) { dx = 0; dy = 0; dw = w; dh = h; }
    if (dx + dw > w) dw = w - dx;
    if (dy + dh > h) dh = h - dy;
    if (dw <= 0 || dh <= 0) return;
    const std::uint8_t* p = static_cast<const std::uint8_t*>(bgra) + (std::size_t)dy * (std::size_t)stride + (std::size_t)dx * 4u;
    QueueUpload(kTexUi, p, (std::uint32_t)dx, (std::uint32_t)dy, (std::uint32_t)dw, (std::uint32_t)dh, 4, (std::uint32_t)stride);
}

void DrawUiLayer(int dst_x, int dst_y, int fb_w, int fb_h) {
    if (!Drawing() || fb_w <= 0 || fb_h <= 0) return;
    Texture& t = g_tex[kTexUi];
    if (!t.img) return;
    PushRect(kTexUi, 0, (float)dst_x, (float)dst_y, (float)(dst_x + (int)t.w), (float)(dst_y + (int)t.h),
             0.f, 0.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f);
}

void UploadHud(const void* rgba, int w, int h) {
    if (!Drawing() || !rgba || w <= 0 || h <= 0) return;
    Texture& t = g_tex[kTexHud];
    if (!t.img || t.w != (std::uint32_t)w || t.h != (std::uint32_t)h) {
        WaitAll();
        if (!CreateTexture(t, VK_FORMAT_R8G8B8A8_UNORM, (std::uint32_t)w, (std::uint32_t)h, false)) return;
    }
    QueueUpload(kTexHud, rgba, 0, 0, (std::uint32_t)w, (std::uint32_t)h, 4, (std::uint32_t)w * 4u);
}

void UploadCoverage(const void* r8, int texW, int texH, int x, int y, int w, int h, int stride) {
    if (!Drawing() || !r8 || texW <= 0 || texH <= 0 || texW > 4096 || texH > 4096 || stride < texW) return;
    Texture& t = g_tex[kTexCover];
    if (!t.img || t.w != (std::uint32_t)texW || t.h != (std::uint32_t)texH) {
        WaitAll();
        if (!CreateTexture(t, VK_FORMAT_R8_UNORM, (std::uint32_t)texW, (std::uint32_t)texH, true)) return;
        x = 0; y = 0; w = texW; h = texH;
    }
    if (x < 0 || y < 0 || x >= texW || y >= texH || w <= 0 || h <= 0) return;
    if (w > texW - x) w = texW - x;
    if (h > texH - y) h = texH - y;
    const std::uint8_t* p = static_cast<const std::uint8_t*>(r8) + (std::size_t)y * (std::size_t)stride + (std::size_t)x;
    QueueUpload(kTexCover, p, (std::uint32_t)x, (std::uint32_t)y, (std::uint32_t)w, (std::uint32_t)h, 1, (std::uint32_t)stride);
}

void DrawCoverage(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1,
                  float r, float g, float b, float a) {
    if (!Drawing() || !g_tex[kTexCover].img || x1 <= x0 || y1 <= y0) return;
    PushRect(kTexCover, kModeTop, x0, y0, x1, y1, u0, v0, u1, v1, r, g, b, a, -1.f);
}

void UploadRgba(Tex tex, const void* rgba, int texW, int texH, int x, int y, int w, int h, int stride) {
    if (!Drawing() || !rgba || texW <= 0 || texH <= 0 || texW > 4096 || texH > 4096 || stride < texW * 4) return;
    Texture& t = g_tex[tex];
    if (!t.img || t.w != (std::uint32_t)texW || t.h != (std::uint32_t)texH) {
        WaitAll();
        if (!CreateTexture(t, VK_FORMAT_R8G8B8A8_UNORM, (std::uint32_t)texW, (std::uint32_t)texH, false)) return;
        x = 0; y = 0; w = texW; h = texH;
    }
    if (x < 0 || y < 0 || x >= texW || y >= texH || w <= 0 || h <= 0) return;
    if (w > texW - x) w = texW - x;
    if (h > texH - y) h = texH - y;
    const std::uint8_t* p = static_cast<const std::uint8_t*>(rgba) + (std::size_t)y * (std::size_t)stride + (std::size_t)x * 4u;
    QueueUpload(tex, p, (std::uint32_t)x, (std::uint32_t)y, (std::uint32_t)w, (std::uint32_t)h, 4, (std::uint32_t)stride);
}

void DrawRgba(Tex tex, float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1,
              float r, float g, float b, float a) {
    if (!Drawing() || !g_tex[tex].img || x1 <= x0 || y1 <= y0) return;
    PushRect(tex, kModeTop | kModeStraight, x0, y0, x1, y1, u0, v0, u1, v1, r, g, b, a, -1.f);
}

void UploadImage(const void* rgba, int texW, int texH, int x, int y, int w, int h, int stride) {
    UploadRgba(kTexImage, rgba, texW, texH, x, y, w, h, stride);
}

void DrawImage(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1,
               float r, float g, float b, float a) {
    DrawRgba(kTexImage, x0, y0, x1, y1, u0, v0, u1, v1, r, g, b, a);
}

void UploadCanvas(const void* rgba, int texW, int texH, int x, int y, int w, int h, int stride) {
    UploadRgba(kTexCanvas, rgba, texW, texH, x, y, w, h, stride);
}

void DrawCanvas(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1,
                float r, float g, float b, float a) {
    DrawRgba(kTexCanvas, x0, y0, x1, y1, u0, v0, u1, v1, r, g, b, a);
}

void DrawFlatRoundRect(float x, float y, float w, float h, float rad, float r, float g, float b, float a) {
    if (!Drawing()) return;
    RoundFill(x, y, w, h, rad, r, g, b, a, -1.f, kModeTop);
}

void DrawRoundRing(float x, float y, float w, float h, float rad, float width, float r, float g, float b, float a) {
    if (!Drawing()) return;
    RoundRing(x, y, w, h, rad, width, r, g, b, a, kModeTop);
}

void DrawHud(int dst_x, int dst_y, int dst_w, int dst_h, int fb_w, int fb_h) {
    if (!Drawing() || dst_w <= 0 || dst_h <= 0 || fb_w <= 0 || fb_h <= 0) return;
    if (!g_tex[kTexHud].img) return;
    PushRect(kTexHud, kModeStraight, (float)dst_x, (float)dst_y, (float)(dst_x + dst_w), (float)(dst_y + dst_h),
             0.f, 0.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f);
}

}  // namespace rtx::vkcomposite
