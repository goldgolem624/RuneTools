// Draw-stream hooks (see VkProbe.h). Recording threads keep their own pass state; the pass table
// rotates through three frame slots so timestamp results can be read two presents later.

#include "VkProbe.h"
#include "GpuTimeShare.h"

#include <windows.h>
#include <tlhelp32.h>
#include <detours.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <string>

namespace rtx::vkprobe {
bool LookupImage(VkImage img, ImageInfo* out);   // below
namespace {

using LogFn = void (*)(const char*, ...);
LogFn g_log = nullptr;
void (*g_imageDestroyed)(VkImage) = nullptr;
bool  g_attached = false;
VkDevice g_dev = VK_NULL_HANDLE;
float g_tsPeriod = 1.0f;
std::atomic<bool>     g_hide{ false };
std::atomic<bool>     g_inFrameTrial{ false };
std::atomic<bool>     g_timing{ true };
std::atomic<bool>     g_probeNext{ false };
std::atomic<unsigned> g_frame{ 0 };
std::atomic<unsigned> g_worldProbeAt{ 0 };   // frame of the one probe taken with the game world on screen; 0 = not planned yet
// Where this frame's in-frame work went: the pass its camera was taken at, and the pass and draw the
// markers went in ahead of; -1 = not this frame.
std::atomic<int> g_diagScenePass{ -1 }, g_diagIfacePass{ -1 }, g_diagIfaceDraw{ -1 };
std::atomic<unsigned> g_dispatchOutside{ 0 };
std::atomic<unsigned> g_targetW{ 0 }, g_targetH{ 0 };

PFN_vkCmdBeginRenderPass         rBeginRP = nullptr;
PFN_vkCmdBeginRenderPass2        rBeginRP2 = nullptr;
PFN_vkCmdBeginRendering          rBeginRendering = nullptr;
PFN_vkCmdEndRenderPass           rEndRP = nullptr;
PFN_vkCmdEndRenderPass2          rEndRP2 = nullptr;
PFN_vkCmdEndRendering            rEndRendering = nullptr;
PFN_vkCmdDraw                    rDraw = nullptr;
PFN_vkCmdDrawIndexed             rDrawIndexed = nullptr;
PFN_vkCmdDrawIndirect            rDrawIndirect = nullptr;
PFN_vkCmdDrawIndexedIndirect     rDrawIndexedIndirect = nullptr;
PFN_vkCmdDrawIndirectCount       rDrawIndirectCount = nullptr;
PFN_vkCmdDrawIndexedIndirectCount rDrawIndexedIndirectCount = nullptr;
PFN_vkCmdDispatch                rDispatch = nullptr;
PFN_vkCmdDispatchIndirect        rDispatchIndirect = nullptr;
PFN_vkCmdBindPipeline            rBindPipeline = nullptr;
PFN_vkCreateGraphicsPipelines    rCreateGraphicsPipelines = nullptr;
PFN_vkDestroyPipeline            rDestroyPipeline = nullptr;
PFN_vkCreateRenderPass           rCreateRenderPass = nullptr;
PFN_vkCreateRenderPass2          rCreateRenderPass2 = nullptr;
PFN_vkCreateFramebuffer          rCreateFramebuffer = nullptr;
PFN_vkCreateImageView            rCreateImageView = nullptr;
PFN_vkCreateImage                rCreateImage = nullptr;
PFN_vkDestroyImage               rDestroyImage = nullptr;
PFN_vkCreateBuffer               rCreateBuffer = nullptr;
PFN_vkCreateQueryPool            fCreateQueryPool = nullptr;
PFN_vkDestroyQueryPool           fDestroyQueryPool = nullptr;
PFN_vkGetQueryPoolResults        fGetQueryPoolResults = nullptr;
PFN_vkCmdClearAttachments        fCmdClearAttachments = nullptr;
PFN_vkCmdBindDescriptorSets      rBindDescriptorSets = nullptr;
PFN_vkCmdBindVertexBuffers       rBindVertexBuffers = nullptr;
PFN_vkCmdBindIndexBuffer         rBindIndexBuffer = nullptr;
PFN_vkCmdSetViewport             rSetViewport = nullptr;
PFN_vkCmdSetScissor              rSetScissor = nullptr;
PFN_vkBeginCommandBuffer         rBeginCommandBuffer = nullptr;
PFN_vkEndCommandBuffer           rEndCommandBuffer = nullptr;
bool (*g_sceneRecorder)(VkCommandBuffer, VkRenderPass, VkFramebuffer, std::uint32_t, std::uint32_t, unsigned) = nullptr;
PassRecorder g_passRecorder{};
PFN_vkCmdPushConstants           rPushConstants = nullptr;
// Where in the frame the markers go: 1 inside the interface pass, 0 into the finished scene ahead of it.
// `look` is handed to the recorder.
std::atomic<int>      g_where{ 1 };
std::atomic<unsigned> g_look{ 0 };
std::atomic<unsigned> g_statArmed{ 0 }, g_statDrew{ 0 }, g_statScene{ 0 }, g_statInjected{ 0 };
struct DrawRec { unsigned verts; VkShaderModule frag; std::uint8_t depth; };
std::mutex g_recMu; std::vector<DrawRec> g_rec; std::string g_recDesc;   // the scene depth pass of the last probe frame, draw by draw   // interface passes found, and those our markers went into
PFN_vkDestroyFramebuffer         fDestroyFramebuffer = nullptr;
PFN_vkDestroyRenderPass          fDestroyRenderPass = nullptr;
PFN_vkCmdResetQueryPool          fCmdResetQueryPool = nullptr;
PFN_vkCmdWriteTimestamp          fCmdWriteTimestamp = nullptr;
PFN_vkResetQueryPool             fResetQueryPool = nullptr;

struct ViewInfo { VkImage image; VkFormat fmt; VkImageAspectFlags aspect; };
struct RpInfo   { std::vector<VkFormat> fmts; std::vector<VkAttachmentLoadOp> loads; std::vector<VkImageLayout> finals;
                  std::vector<VkSampleCountFlagBits> samples; };   // samples empty: a pass made before the hooks
// The sample count of every depth image seen as a pass's depth attachment, from that pass's
// description: what is known of an image the image hook never saw created.
std::unordered_map<VkImage, VkSampleCountFlagBits> g_depthAttachSamples;
struct FbInfo   { VkRenderPass rp; std::uint32_t w, h; std::vector<VkImageView> views; };

std::mutex g_mapMu;
std::unordered_map<VkImageView, ViewInfo>   g_views;
std::unordered_map<VkRenderPass, RpInfo>    g_rps;
std::unordered_map<VkFramebuffer, FbInfo>   g_fbs;
std::unordered_set<VkPipeline>              g_depthPipes;
std::unordered_set<VkPipeline>              g_dynDepthPipes;
// Depth state of every pipeline, for the frame probe: bit 0 test, bit 1 write, bits 2..4 the compare op.
std::unordered_map<VkPipeline, std::uint8_t> g_pipeDepth;
// The fragment shader of every pipeline: what a draw looks like is decided there (a foliage shader
// discards pixels by its texture's alpha, an opaque one does not), so it is the one key that
// groups draws by material for the frame record.
std::unordered_map<VkPipeline, VkShaderModule> g_pipeFrag;
std::unordered_map<VkImage, ImageInfo>      g_imageInfo;

struct Pass {
    char desc[rtx::gputime::kDescMax];
    unsigned draws, indirect, dispatch, skipped;
    unsigned depthTest, depthWrite, depthOff, depthOps;   // probe frames only: draws by depth state, compare ops seen (bit per op)
    unsigned first[8], firstCount;                       // probe frames only: vertex or index count of the pass's first draws
    VkImage depthImg; VkFormat depthFmt; VkImageLayout depthFinal;
    std::uint32_t w, h;
    int query;      // pair index in the slot's pool, -1 = none
    // every frame: the colour image, the sizes of the first draws, and what the in-frame work did here
    VkImage colourImg;
    unsigned firstAll[6], firstAllCount;
    unsigned marks; int injectAt;   // marks: kMarkCamera, kMarkArmed, kMarkCopy, kMarkInjected, kMarkOver
};
enum : unsigned { kMarkCamera = 1, kMarkArmed = 2, kMarkCopy = 4, kMarkInjected = 8, kMarkOver = 16 };
constexpr int kSlots = 3;
constexpr unsigned kMaxPairs = 256;
std::mutex        g_passMu;
std::vector<Pass> g_slotPasses[kSlots];
VkQueryPool       g_pools[kSlots] = {};
std::atomic<int>  g_slot{ 0 };
std::atomic<unsigned> g_pairs[kSlots] = {};
std::atomic<bool>     g_poolReady[kSlots] = {};   // reset on the GPU at least once
ULONGLONG         g_lastPresentMs = 0;
unsigned          g_frameUs = 0;

VkImage       g_sceneImg = VK_NULL_HANDLE;
VkFormat      g_sceneFmt = VK_FORMAT_UNDEFINED;
VkImageLayout g_sceneLayout = VK_IMAGE_LAYOUT_UNDEFINED;
VkImage       g_actorImg = VK_NULL_HANDLE;
VkFormat      g_actorFmt = VK_FORMAT_UNDEFINED;
VkImageLayout g_actorLayout = VK_IMAGE_LAYOUT_UNDEFINED;
bool          g_actorActive = false;   // the characters' pass was found in the last frame (the image stays between frames)

struct ResStat { std::uint32_t key[4]; unsigned count; };
std::vector<ResStat> g_images, g_buffers;
std::atomic<unsigned> g_imageTotal{ 0 }, g_bufferTotal{ 0 };

rtx::gputime::Share* g_share = nullptr;
HANDLE               g_shareMap = nullptr;

struct ThreadState {
    bool inPass = false;
    int  pass = -1;
    int  slot = 0;
    bool skip = false;
    unsigned draws = 0, indirect = 0, dispatch = 0, skipped = 0;
    std::uint8_t depth = 0;             // depth state of the bound pipeline, while a probe frame is near
    unsigned depthTest = 0, depthWrite = 0, depthOff = 0, depthOps = 0;
    unsigned first[8] = {}, firstCount = 0;
    unsigned firstAll[6] = {}, firstAllCount = 0;   // every frame
    unsigned passMarks = 0; int injectAt = -1;      // the pass about to begin or open now, see Pass::marks
    int lastPass = -1;                              // index of the pass that ended last on this thread
    VkShaderModule frag = VK_NULL_HANDLE;   // of the bound pipeline, probe frames
    // probe frames, the pass that writes the scene depth: every draw's size and material
    DrawRec recs[160]; unsigned recCount = 0;
    // the pass being recorded, and the one that ended before it on this thread
    VkFramebuffer curFb = VK_NULL_HANDLE; VkRenderPass curRp = VK_NULL_HANDLE;
    VkFormat curColour = VK_FORMAT_UNDEFINED; std::uint32_t curColours = 0, curW = 0, curH = 0; bool curDepth = false;
    // the interface pass while it is open and nothing of ours is in it yet; the scene depth while it is lent out
    bool inject = false, borrowed = false; VkCommandBuffer lentIn = VK_NULL_HANDLE;
    // The colour image of the pass open now, and the image the frame's finished scene was copied into
    // (a full-screen quad in an interface-shaped pass): the markers go only into that image.
    VkImage curColourImg = VK_NULL_HANDLE, copyImg = VK_NULL_HANDLE, armedImg = VK_NULL_HANDLE; unsigned copyFrame = ~0u;
    // the frame whose scene pass has begun on this thread (the frame's camera is taken then)
    unsigned sceneFrame = ~0u;
    // The interface-shaped pass open now (armed), and one of this frame that ended without the
    // interface starting in it (compOpen): the game then draws its interface somewhere else, a target
    // of its own at another size, and the markers go over that pass's image once anything else begins.
    bool armed = false, compOpen = false; VkCommandBuffer compCmd = VK_NULL_HANDLE; unsigned compFrame = ~0u;
    VkFramebuffer compFb = VK_NULL_HANDLE; VkRenderPass compRp = VK_NULL_HANDLE;
    std::uint32_t compW = 0, compH = 0; VkImage compDepth = VK_NULL_HANDLE; int compPass = -1;
    // The frame the world was last drawn in, and the frame the interface pass was last taken in.
    // Together they place the interface pass in the frame without relying on which pass ran before it.
    unsigned sceneSeenFrame = ~0u, ifaceFrame = ~0u;
    VkFramebuffer prevFb = VK_NULL_HANDLE; VkRenderPass prevRp = VK_NULL_HANDLE;
    VkFormat prevColour = VK_FORMAT_UNDEFINED; std::uint32_t prevColours = 0, prevW = 0, prevH = 0, prevDraws = 0; bool prevDepth = false;
};
thread_local ThreadState t;

// What the game has bound in the command buffer this thread is recording. Drawing of our own in
// the middle of that command buffer replaces all of it, and the game does not bind again what it
// believes is still bound, so afterwards it is put back exactly.
struct DescCall { VkPipelineLayout layout; std::uint32_t first, count, dynCount; VkDescriptorSet sets[8]; std::uint32_t dyn[32]; };
struct PushCall { VkPipelineLayout layout; VkShaderStageFlags stages; std::uint32_t offset, size; unsigned char data[256]; };
struct Bound {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    std::vector<DescCall> sets;
    std::vector<PushCall> pushes;
    VkBuffer vb[8] = {}; VkDeviceSize vbOff[8] = {}; std::uint32_t vbMask = 0;
    VkBuffer ib = VK_NULL_HANDLE; VkDeviceSize ibOff = 0; VkIndexType ibType = VK_INDEX_TYPE_UINT16;
    VkViewport viewport{}; bool hasViewport = false;
    VkRect2D scissor{}; bool hasScissor = false;
    bool ours = false;                  // our own recording is passing through the hooks: not the game's state
};
thread_local Bound tb;
inline Bound* GameState(VkCommandBuffer cmd) {
    if (tb.ours) return nullptr;
    if (tb.cmd != cmd) { tb = Bound{}; tb.cmd = cmd; }
    return &tb;
}

// The probe reports the frames that end at 300 and 3000 and any frame asked for; the depth
// tally costs a map lookup per pipeline bind, so it only runs around those.
bool ProbeNear() {
    const unsigned f = g_frame.load(std::memory_order_relaxed);
    const unsigned world = g_worldProbeAt.load(std::memory_order_relaxed);
    return g_probeNext.load(std::memory_order_relaxed) || (f >= 297 && f <= 300) || (f >= 2997 && f <= 3000) ||
           (world && f + 3 >= world && f <= world);
}
void TallyDepth(unsigned size = 0) {
    if (!ProbeNear()) return;
    if (t.firstCount < 8) t.first[t.firstCount++] = size;
    if (t.recCount < 160) t.recs[t.recCount++] = { size, t.frag, t.depth };
    if (t.depth & 1) ++t.depthTest;
    if (t.depth & 2) ++t.depthWrite;
    if (!(t.depth & 3)) ++t.depthOff;
    if (t.depth & 1) t.depthOps |= 1u << ((t.depth >> 2) & 7);
}

const char* FmtName(VkFormat f) {
    switch ((int)f) {
        case 9: return "R8_UNORM"; case 16: return "R8G8_UNORM"; case 37: return "R8G8B8A8_UNORM"; case 43: return "R8G8B8A8_SRGB";
        case 44: return "B8G8R8A8_UNORM"; case 50: return "B8G8R8A8_SRGB"; case 64: return "A2B10G10R10_UNORM";
        case 76: return "R16_SFLOAT"; case 83: return "R16G16_SFLOAT"; case 91: return "R16G16B16A16_UNORM"; case 97: return "R16G16B16A16_SFLOAT";
        case 100: return "R32G32_SFLOAT"; case 103: return "R32_SFLOAT"; case 109: return "R32G32B32A32_SFLOAT"; case 122: return "B10G11R11_UFLOAT";
        case 124: return "D16_UNORM"; case 126: return "D32_SFLOAT"; case 127: return "S8_UINT"; case 129: return "D24_UNORM_S8_UINT"; case 130: return "D32_SFLOAT_S8_UINT";
        case 98: return "R32_UINT"; case 74: return "R16_UINT"; case 13: return "R8_UINT"; case 4: return "R4G4B4A4";
        case 131: return "BC1_RGB_UNORM"; case 133: return "BC1_RGBA_UNORM"; case 137: return "BC3_UNORM"; case 139: return "BC4_UNORM"; case 141: return "BC5_UNORM"; case 145: return "BC7_UNORM"; case 146: return "BC7_SRGB";
        default: return nullptr;
    }
}
void AppendFmt(char* buf, size_t cap, VkFormat f) {
    size_t n = std::strlen(buf);
    const char* nm = FmtName(f);
    if (nm) std::snprintf(buf + n, cap - n, "%s", nm);
    else    std::snprintf(buf + n, cap - n, "fmt%d", (int)f);
}
void Cat(char* buf, size_t cap, const char* s) { std::strncat(buf, s, cap - std::strlen(buf) - 1); }

inline bool IsDepth(VkFormat f) { return (int)f >= 124 && (int)f <= 130; }

int BeginPass(VkCommandBuffer cmd, const char* kind, std::uint32_t w, std::uint32_t h,
              const VkFormat* colors, const VkAttachmentLoadOp* loads, std::uint32_t ncolor,
              VkFormat depth, VkAttachmentLoadOp depthLoad, VkImage depthImg, VkImageLayout depthFinal) {
    Pass p{};
    p.depthImg = depthImg; p.depthFmt = depth; p.depthFinal = depthFinal; p.w = w; p.h = h; p.query = -1;
    std::snprintf(p.desc, sizeof(p.desc), "%s %ux%u [", kind, w, h);
    for (std::uint32_t i = 0; i < ncolor; ++i) {
        if (i) Cat(p.desc, sizeof(p.desc), ",");
        AppendFmt(p.desc, sizeof(p.desc), colors[i]);
        if (loads && loads[i] == VK_ATTACHMENT_LOAD_OP_CLEAR) Cat(p.desc, sizeof(p.desc), "*");
        if (loads && loads[i] == VK_ATTACHMENT_LOAD_OP_DONT_CARE) Cat(p.desc, sizeof(p.desc), "~");   // starts from nothing: its first draw fills it
    }
    Cat(p.desc, sizeof(p.desc), "]");
    if (depth != VK_FORMAT_UNDEFINED) {
        Cat(p.desc, sizeof(p.desc), " D[");
        AppendFmt(p.desc, sizeof(p.desc), depth);
        if (depthLoad == VK_ATTACHMENT_LOAD_OP_CLEAR) Cat(p.desc, sizeof(p.desc), "*");
        Cat(p.desc, sizeof(p.desc), "]");
    }
    const int slot = g_slot.load(std::memory_order_relaxed);
    t.slot = slot;
    if (g_pools[slot] && fCmdWriteTimestamp && g_timing.load(std::memory_order_relaxed) && g_poolReady[slot].load(std::memory_order_relaxed)) {
        unsigned pair = g_pairs[slot].fetch_add(1, std::memory_order_relaxed);
        if (pair < kMaxPairs) {
            p.query = (int)pair;
            fCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_pools[slot], pair * 2);
        }
    }
    std::lock_guard<std::mutex> lk(g_passMu);
    auto& passes = g_slotPasses[slot];
    if (passes.size() >= 256) return -1;
    passes.push_back(p);
    return (int)passes.size() - 1;
}

// Returns the query pair to close, or -1. The end timestamp is written by the caller after the
// pass instance has ended: inside a pass executing secondary command buffers it would be illegal.
int EndPass() {
    int query = -1;
    if (t.pass >= 0) {
        std::lock_guard<std::mutex> lk(g_passMu);
        auto& passes = g_slotPasses[t.slot];
        if ((size_t)t.pass < passes.size()) {
            Pass& p = passes[(size_t)t.pass];
            p.draws += t.draws; p.indirect += t.indirect; p.dispatch += t.dispatch; p.skipped += t.skipped;
            p.depthTest += t.depthTest; p.depthWrite += t.depthWrite; p.depthOff += t.depthOff; p.depthOps |= t.depthOps;
            for (unsigned i = 0; i < t.firstCount && p.firstCount < 8; ++i) p.first[p.firstCount++] = t.first[i];
            p.colourImg = t.curColourImg; p.marks |= t.passMarks; p.injectAt = t.injectAt;
            for (unsigned i = 0; i < t.firstAllCount && p.firstAllCount < 6; ++i) p.firstAll[p.firstAllCount++] = t.firstAll[i];
            // the draw-by-draw record, kept for the one pass that writes the scene depth
            if (t.recCount && t.depthWrite >= 20 && t.curDepth) {
                std::lock_guard<std::mutex> lk2(g_recMu);
                if (g_rec.empty()) { g_rec.assign(t.recs, t.recs + t.recCount); g_recDesc = p.desc; }
            }
            query = p.query;
        }
    }
    t.prevFb = t.curFb; t.prevRp = t.curRp; t.prevColour = t.curColour; t.prevColours = t.curColours;
    t.prevW = t.curW; t.prevH = t.curH; t.prevDepth = t.curDepth; t.prevDraws = t.draws + t.indirect;
    t.curFb = VK_NULL_HANDLE; t.curRp = VK_NULL_HANDLE;
    t.lastPass = t.pass;
    t.inPass = false; t.pass = -1; t.draws = t.indirect = t.dispatch = t.skipped = 0;
    t.depthTest = t.depthWrite = t.depthOff = t.depthOps = 0; t.firstCount = 0; t.recCount = 0;
    t.firstAllCount = 0; t.passMarks = 0; t.injectAt = -1; t.curColourImg = VK_NULL_HANDLE;
    return query;
}
void CloseQuery(VkCommandBuffer cmd, int slot, int query) {
    if (query >= 0 && g_pools[slot] && fCmdWriteTimestamp)
        fCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_pools[slot], (std::uint32_t)query * 2 + 1);
}

void FromRenderPass(const VkRenderPassBeginInfo* info, VkFormat* colors, VkAttachmentLoadOp* loads, std::uint32_t& nc,
                    VkFormat& depth, VkAttachmentLoadOp& dload, VkImage& depthImg, VkImageLayout& depthFinal,
                    std::uint32_t& w, std::uint32_t& h) {
    nc = 0; depth = VK_FORMAT_UNDEFINED; dload = VK_ATTACHMENT_LOAD_OP_DONT_CARE; depthImg = VK_NULL_HANDLE; depthFinal = VK_IMAGE_LAYOUT_UNDEFINED;
    w = info->renderArea.extent.width; h = info->renderArea.extent.height;
    std::lock_guard<std::mutex> lk(g_mapMu);
    auto rp = g_rps.find(info->renderPass);
    auto fb = g_fbs.find(info->framebuffer);
    if (rp == g_rps.end()) {
        // A render pass made before the hooks were in (the module attached to a running client). Its
        // attachments are taken from the framebuffer's views instead, once those are all known: the
        // formats are exact, the load ops are taken as LOAD and a depth attachment as left in the
        // layout the game keeps its depth in, which is what the barriers around our reads need.
        if (fb == g_fbs.end() || fb->second.views.empty()) return;
        RpInfo made;
        for (VkImageView v : fb->second.views) {
            auto it = g_views.find(v);
            if (it == g_views.end()) return;
            made.fmts.push_back(it->second.fmt); made.loads.push_back(VK_ATTACHMENT_LOAD_OP_LOAD);
            made.finals.push_back(IsDepth(it->second.fmt) ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        }
        rp = g_rps.emplace(info->renderPass, made).first;
        static unsigned s_said = 0;
        if (s_said < 8 && g_log) { ++s_said; g_log("render pass %p was made before the hooks: %zu attachments taken from its framebuffer", (void*)info->renderPass, made.fmts.size()); }
    }
    for (size_t i = 0; i < rp->second.fmts.size(); ++i) {
        VkFormat f = rp->second.fmts[i];
        if (IsDepth(f)) {
            depth = f; dload = rp->second.loads[i]; depthFinal = rp->second.finals[i];
            if (fb != g_fbs.end() && i < fb->second.views.size()) {
                auto v = g_views.find(fb->second.views[i]);
                if (v != g_views.end()) depthImg = v->second.image;
            }
            if (depthImg && i < rp->second.samples.size()) g_depthAttachSamples[depthImg] = rp->second.samples[i];
        } else if (nc < 8) { colors[nc] = f; loads[nc] = rp->second.loads[i]; ++nc; }
    }
    if (fb != g_fbs.end() && w == 0) { w = fb->second.w; h = fb->second.h; }
}

// ---- Drawing inside the game's frame -------------------------------------------------------
// The frame ends like this: a chain of full screen passes finishes the scene in a 16 bit float
// image, then a pass on an 8 bit image that keeps its contents copies that scene in and paints the
// whole interface over it. Between the two, the finished scene is complete and nothing of the
// interface exists yet: what is put into the scene image there ends up under every window,
// tooltip and menu of the game, with no part of the interface to cut around.
// It is done in a render pass of our own, between two of the game's, and with a clear command:
// no pipeline, descriptor set or buffer is bound, so nothing the game has bound is disturbed.
void RestoreGameState(VkCommandBuffer cmd) {
    if (tb.cmd != cmd) return;
    if (tb.pipeline && rBindPipeline) rBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, tb.pipeline);
    if (rBindDescriptorSets)
        for (const auto& c : tb.sets)
            rBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, c.layout, c.first, c.count, c.sets, c.dynCount, c.dynCount ? c.dyn : nullptr);
    if (rBindVertexBuffers)
        for (std::uint32_t i = 0; i < 8; ++i)
            if (tb.vbMask & (1u << i)) rBindVertexBuffers(cmd, i, 1, &tb.vb[i], &tb.vbOff[i]);
    if (tb.ib && rBindIndexBuffer) rBindIndexBuffer(cmd, tb.ib, tb.ibOff, tb.ibType);
    if (tb.hasViewport && rSetViewport) rSetViewport(cmd, 0, 1, &tb.viewport);
    if (tb.hasScissor && rSetScissor) rSetScissor(cmd, 0, 1, &tb.scissor);
    if (rPushConstants)
        for (const auto& c : tb.pushes) rPushConstants(cmd, c.layout, c.stages, c.offset, c.size, c.data);
}

void VKAPI_CALL HookPushConstants(VkCommandBuffer cmd, VkPipelineLayout layout, VkShaderStageFlags stages, std::uint32_t offset, std::uint32_t size, const void* values) {
    if (Bound* g = GameState(cmd)) {
        if (values && size && size <= 256) {
            // the same range again replaces the earlier call; the rest are replayed in the order they came
            for (size_t i = 0; i < g->pushes.size();) {
                const PushCall& o = g->pushes[i];
                if (o.stages == stages && o.offset >= offset && o.offset + o.size <= offset + size) g->pushes.erase(g->pushes.begin() + (std::ptrdiff_t)i); else ++i;
            }
            if (g->pushes.size() < 8) {
                PushCall c{}; c.layout = layout; c.stages = stages; c.offset = offset; c.size = size;
                std::memcpy(c.data, values, size);
                g->pushes.push_back(c);
            }
        } else {
            g->pushes.clear();
        }
    }
    rPushConstants(cmd, layout, stages, offset, size, values);
}

void VKAPI_CALL HookBindDescriptorSets(VkCommandBuffer cmd, VkPipelineBindPoint bp, VkPipelineLayout layout, std::uint32_t first, std::uint32_t count,
                                       const VkDescriptorSet* sets, std::uint32_t dynCount, const std::uint32_t* dyn) {
    Bound* g = bp == VK_PIPELINE_BIND_POINT_GRAPHICS ? GameState(cmd) : nullptr;
    if (g && sets && count && count <= 8 && dynCount <= 32) {
        // a call that covers an earlier one replaces it; the rest are replayed in the order they came
        for (size_t i = 0; i < g->sets.size();) {
            const DescCall& o = g->sets[i];
            if (o.first >= first && o.first + o.count <= first + count) g->sets.erase(g->sets.begin() + (std::ptrdiff_t)i); else ++i;
        }
        if (g->sets.size() < 16) {
            DescCall c{}; c.layout = layout; c.first = first; c.count = count; c.dynCount = dynCount;
            for (std::uint32_t i = 0; i < count; ++i) c.sets[i] = sets[i];
            for (std::uint32_t i = 0; i < dynCount; ++i) c.dyn[i] = dyn[i];
            g->sets.push_back(c);
        }
    } else if (g) {
        g->sets.clear();                 // more than this keeps: better to restore nothing than half
    }
    rBindDescriptorSets(cmd, bp, layout, first, count, sets, dynCount, dyn);
}
void VKAPI_CALL HookBindVertexBuffers(VkCommandBuffer cmd, std::uint32_t first, std::uint32_t count, const VkBuffer* bufs, const VkDeviceSize* offs) {
    if (Bound* g = GameState(cmd))
        for (std::uint32_t i = 0; bufs && offs && i < count && first + i < 8; ++i) { g->vb[first + i] = bufs[i]; g->vbOff[first + i] = offs[i]; g->vbMask |= 1u << (first + i); }
    rBindVertexBuffers(cmd, first, count, bufs, offs);
}
void VKAPI_CALL HookBindIndexBuffer(VkCommandBuffer cmd, VkBuffer buf, VkDeviceSize off, VkIndexType type) {
    if (Bound* g = GameState(cmd)) { g->ib = buf; g->ibOff = off; g->ibType = type; }
    rBindIndexBuffer(cmd, buf, off, type);
}
void VKAPI_CALL HookSetViewport(VkCommandBuffer cmd, std::uint32_t first, std::uint32_t count, const VkViewport* v) {
    if (Bound* g = GameState(cmd)) if (v && first == 0 && count) { g->viewport = v[0]; g->hasViewport = true; }
    rSetViewport(cmd, first, count, v);
}
void VKAPI_CALL HookSetScissor(VkCommandBuffer cmd, std::uint32_t first, std::uint32_t count, const VkRect2D* r) {
    if (Bound* g = GameState(cmd)) if (r && first == 0 && count) { g->scissor = r[0]; g->hasScissor = true; }
    rSetScissor(cmd, first, count, r);
}
VkResult VKAPI_CALL HookBeginCommandBuffer(VkCommandBuffer cmd, const VkCommandBufferBeginInfo* info) {
    if (tb.cmd == cmd && !tb.ours) tb = Bound{};   // recorded afresh: nothing is bound in it
    if (t.compCmd == cmd) t.compOpen = false;
    return rBeginCommandBuffer(cmd, info);
}

// on its own: a function with a guarded call may not also hold objects that need unwinding
bool CallRecorder(VkCommandBuffer cmd, VkRenderPass rp, VkFramebuffer fb, std::uint32_t w, std::uint32_t h) {
    __try { return g_sceneRecorder(cmd, rp, fb, w, h, g_look.load(std::memory_order_relaxed)); } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool CallBorrow(VkCommandBuffer cmd, VkImage passDepth) {
    __try { return g_passRecorder.borrow(cmd, passDepth); } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
void CallGiveBack(VkCommandBuffer cmd) {
    __try { g_passRecorder.giveBack(cmd); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
bool CallSceneBegins() {
    __try { g_passRecorder.sceneBegins(); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// What the game draws its lit scene into: 16 bit float colour, or the packed 11/11/10 bit float it
// uses instead at other graphics settings. Never an 8 bit format: the depth pre-pass and the
// interface use those.
bool IsSceneColour(VkFormat f) {
    return f == VK_FORMAT_R16G16B16A16_SFLOAT || f == VK_FORMAT_B10G11R11_UFLOAT_PACK32;
}
// The scene colour pass: client size, one float colour attachment, on the depth image the scene
// depth was taken from, the first such pass of the frame. Nothing of ours goes into it: when it
// begins, the camera the game draws this frame's world with is taken for the frame's markers.
bool IsScenePass(const VkFormat* colours, std::uint32_t nc, VkImage depthImg, std::uint32_t w, std::uint32_t h) {
    const unsigned tw = g_targetW.load(), th = g_targetH.load();
    if (nc != 1 || !IsSceneColour(colours[0]) || !depthImg || !tw || w != tw || h != th) return false;
    std::lock_guard<std::mutex> lk(g_passMu);
    return depthImg == g_sceneImg;
}
// A pass at client size on the scene's own depth image: the world is being drawn. Used only as
// "the world has happened this frame", which is what tells the interface pass apart from the passes
// that run before the world.
bool OnSceneDepth(VkImage depthImg, std::uint32_t w, std::uint32_t h) {
    const unsigned tw = g_targetW.load(), th = g_targetH.load();
    if (!depthImg || !tw || w != tw || h != th) return false;
    std::lock_guard<std::mutex> lk(g_passMu);
    return depthImg == g_sceneImg;
}

// The interface pass, recognised on its own terms: client size, one 8 bit colour attachment that
// keeps what is already in it, and a depth image of its own rather than the scene's. Taken once a
// frame and only after the world has been drawn.
//
// It used to be recognised by the pass before it instead, a single-draw full-screen pass on the
// scene image. That pass is part of the game's post-processing, and at low detail settings it runs
// at a fraction of the client size or not at all, so the interface pass was never found and the
// whole feature quietly fell back to drawing over the game instead of inside it.
VkImage ColourImageOf(VkFramebuffer fbh, VkRenderPass rph) {
    std::lock_guard<std::mutex> lk(g_mapMu);
    auto fb = g_fbs.find(fbh); auto rp = g_rps.find(rph);
    if (fb == g_fbs.end() || rp == g_rps.end()) return VK_NULL_HANDLE;
    for (size_t i = 0; i < fb->second.views.size() && i < rp->second.fmts.size(); ++i) {
        if (IsDepth(rp->second.fmts[i])) continue;
        auto v = g_views.find(fb->second.views[i]);
        return v != g_views.end() ? v->second.image : VK_NULL_HANDLE;
    }
    return VK_NULL_HANDLE;
}
bool InterfaceShaped(const VkFormat* colours, const VkAttachmentLoadOp* loads, std::uint32_t nc,
                     VkFormat depth, VkImage depthImg, std::uint32_t w, std::uint32_t h) {
    if (nc != 1 || colours[0] != VK_FORMAT_R8G8B8A8_UNORM || loads[0] != VK_ATTACHMENT_LOAD_OP_LOAD) return false;
    if (depth == VK_FORMAT_UNDEFINED || !depthImg) return false;
    const unsigned tw = g_targetW.load(), th = g_targetH.load();
    if (!tw || w != tw || h != th) return false;
    std::lock_guard<std::mutex> lk(g_passMu);
    return depthImg != g_sceneImg;
}
bool InterfacePassBegins(const VkFormat* colours, const VkAttachmentLoadOp* loads, std::uint32_t nc,
                         VkFormat depth, VkImage depthImg, std::uint32_t w, std::uint32_t h) {
    const unsigned f = g_frame.load(std::memory_order_relaxed);
    if (t.sceneSeenFrame != f || t.ifaceFrame == f) return false;
    return InterfaceShaped(colours, loads, nc, depth, depthImg, w, h);
}

void ScenePassBegins() {
    if (!g_passRecorder.sceneBegins) return;
    const unsigned f = g_frame.load(std::memory_order_relaxed);
    if (t.sceneFrame == f) return;                       // one scene pass per frame; a later one is effects
    t.sceneFrame = f;
    t.passMarks |= kMarkCamera;
    g_diagScenePass.store(t.pass, std::memory_order_relaxed);
    if (CallSceneBegins()) g_statScene.fetch_add(1, std::memory_order_relaxed);
}
bool CallPassRecord(VkCommandBuffer cmd, VkRenderPass rp, std::uint32_t w, std::uint32_t h, bool borrowed) {
    __try { return g_passRecorder.record(cmd, rp, w, h, borrowed, g_look.load(std::memory_order_relaxed)); } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// A pass shaped like the interface pass is about to begin: lend the scene depth out for its length.
// The markers belong in the image the game has just copied the finished scene into (with a
// full-screen quad), right where its interface starts there. Passes of the same shape that never
// receive that copy are the game's own interface layers, drawn apart and laid over the frame later
// (a tooltip that opens with new text is one); markers put into one of those vanished from that
// frame. So the markers go in at one of two places, both in the scene-copy image:
// - the first interface batch after the copy (InjectInPass). While something is hovered the game
//   splits the start of its interface in two, a pass holding only full-screen quads and then one with
//   the outline's composite quad and the batches, so a pass ending without a batch leaves the frame
//   open for the next pass of this shape;
// - anything else beginning after a pass that took the copy but no batch (DrawOverComposite): the
//   game draws its interface into a target of its own at another size and lays it over this image
//   later, so the markers go over this pass's image right then.
void ArmInterfacePass(VkCommandBuffer cmd, VkImage passDepth, VkFramebuffer fb, VkRenderPass rp, std::uint32_t w, std::uint32_t h) {
    if (!g_passRecorder.record || !g_passRecorder.borrow || !g_passRecorder.giveBack) return;
    tb.ours = true;
    t.borrowed = CallBorrow(cmd, passDepth);
    tb.ours = false;
    t.lentIn = cmd;
    t.inject = true; t.armed = true; t.armedImg = t.curColourImg;
    t.passMarks |= kMarkArmed;
    t.compFb = fb; t.compRp = rp; t.compW = w; t.compH = h; t.compDepth = passDepth;
    g_statArmed.fetch_add(1, std::memory_order_relaxed);
    g_diagIfacePass.store(t.pass, std::memory_order_relaxed);
}
// The interface pass opens by painting the finished scene over the whole target: a strip of 4, or two
// triangles of 6, depending on the game's graphics settings. Our markers go in after that, ahead of
// the first real interface batch. Put in before it, the scene painted over them and let them through
// only where their visibility mark left the scene partly see-through: labels vanished, the rest
// came out washed white.
constexpr std::uint32_t kSceneCopyMaxVerts = 6;
// Ahead of the frame's first interface batch, in whichever interface-shaped pass it comes: our markers.
// A pass that ends without one gives the depth back and leaves the frame open for the next such pass.
void InjectInPass(VkCommandBuffer cmd) {
    t.inject = false;
    if (cmd != t.lentIn) return;
    t.ifaceFrame = g_frame.load(std::memory_order_relaxed);   // one interface injection a frame
    t.compOpen = false;
    t.passMarks |= kMarkInjected; t.injectAt = (int)t.draws;
    g_statInjected.fetch_add(1, std::memory_order_relaxed);
    tb.ours = true;
    const bool drew = CallPassRecord(cmd, t.curRp, t.curW, t.curH, t.borrowed);
    tb.ours = false;
    if (drew) { RestoreGameState(cmd); g_statDrew.fetch_add(1, std::memory_order_relaxed); g_diagIfaceDraw.store((int)t.draws, std::memory_order_relaxed); }
    static bool s_said = false;
    if (drew && !s_said && g_log) { s_said = true; g_log("in-frame: markers recorded inside the interface pass, %ux%u, scene depth lent %d", t.curW, t.curH, t.borrowed ? 1 : 0); }
}
void InterfacePassEnded(VkCommandBuffer cmd) {
    const unsigned f = g_frame.load(std::memory_order_relaxed);
    if (t.armed && cmd == t.lentIn && t.ifaceFrame != f && t.copyFrame == f && t.copyImg == t.armedImg) {
        t.compOpen = true; t.compCmd = cmd; t.compFrame = f; t.compPass = t.lastPass;
    }
    t.armed = false;
    if (!t.borrowed || cmd != t.lentIn) { t.borrowed = false; return; }
    t.borrowed = false;
    tb.ours = true;
    CallGiveBack(cmd);
    tb.ours = false;
}

struct TrialPass { VkImageLayout layout; VkRenderPass rp; };
std::vector<TrialPass> g_trialPasses;                          // under g_mapMu
struct Retired { VkFramebuffer fb; unsigned frame; };
std::vector<Retired> g_retired;                                // under g_mapMu: framebuffers still in use by the GPU

// The markers over the image of an interface-shaped pass that has already ended, in a render pass of
// our own on that pass's attachments: same formats, contents kept, handed back in the layouts the
// game's pass left them in. Our interface pipelines work in it as they do in the game's pass.
struct CompPass { VkFormat colour, depth; VkImageLayout colourLayout, depthLayout; VkRenderPass rp; };
std::vector<CompPass> g_compPasses;                            // under g_mapMu
void DrawOverComposite(VkCommandBuffer cmd) {
    t.compOpen = false;
    const unsigned f = g_frame.load(std::memory_order_relaxed);
    if (t.compFrame != f || t.ifaceFrame == f || !g_passRecorder.record) return;
    if (!rCreateRenderPass || !rCreateFramebuffer || !rBeginRP || !rEndRP || !fDestroyFramebuffer) return;
    VkImageView views[2] = {}; VkFormat fmts[2] = {}; VkImageLayout lays[2] = {}; VkRenderPass ours = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lk(g_mapMu);
        auto fb = g_fbs.find(t.compFb); auto rp = g_rps.find(t.compRp);
        if (fb == g_fbs.end() || rp == g_rps.end() || fb->second.views.size() != 2 || rp->second.fmts.size() != 2) return;
        for (int i = 0; i < 2; ++i) {   // colour first, then depth, in whichever order the game lists them
            const int at = IsDepth(rp->second.fmts[i]) ? 1 : 0;
            if (views[at]) return;
            if (!rp->second.samples.empty() && rp->second.samples[i] != VK_SAMPLE_COUNT_1_BIT) return;
            views[at] = fb->second.views[i]; fmts[at] = rp->second.fmts[i]; lays[at] = rp->second.finals[i];
        }
        if (!views[0] || !views[1] || lays[0] == VK_IMAGE_LAYOUT_UNDEFINED || lays[1] == VK_IMAGE_LAYOUT_UNDEFINED) return;
        for (const auto& p : g_compPasses)
            if (p.colour == fmts[0] && p.depth == fmts[1] && p.colourLayout == lays[0] && p.depthLayout == lays[1]) ours = p.rp;
    }
    if (!ours) {
        VkAttachmentDescription att[2]{};
        for (int i = 0; i < 2; ++i) {
            att[i].format = fmts[i]; att[i].samples = VK_SAMPLE_COUNT_1_BIT;
            att[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; att[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            att[i].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD; att[i].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
            att[i].initialLayout = lays[i]; att[i].finalLayout = lays[i];
        }
        VkAttachmentReference colourRef{ 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
        VkAttachmentReference depthRef{ 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
        VkSubpassDescription sub{}; sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 1; sub.pColorAttachments = &colourRef; sub.pDepthStencilAttachment = &depthRef;
        VkRenderPassCreateInfo ci{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
        ci.attachmentCount = 2; ci.pAttachments = att; ci.subpassCount = 1; ci.pSubpasses = &sub;
        if (rCreateRenderPass(g_dev, &ci, nullptr, &ours) != VK_SUCCESS || !ours) return;
        std::lock_guard<std::mutex> lk(g_mapMu);
        g_compPasses.push_back({ fmts[0], fmts[1], lays[0], lays[1], ours });
    }
    VkFramebufferCreateInfo fi{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
    fi.renderPass = ours; fi.attachmentCount = 2; fi.pAttachments = views; fi.width = t.compW; fi.height = t.compH; fi.layers = 1;
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (rCreateFramebuffer(g_dev, &fi, nullptr, &fb) != VK_SUCCESS || !fb) return;
    { std::lock_guard<std::mutex> lk(g_mapMu); g_retired.push_back({ fb, f }); }

    t.ifaceFrame = f;   // one interface injection a frame
    g_statInjected.fetch_add(1, std::memory_order_relaxed);
    tb.ours = true;
    const bool borrowed = CallBorrow(cmd, t.compDepth);
    VkRenderPassBeginInfo bi{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    bi.renderPass = ours; bi.framebuffer = fb; bi.renderArea = { { 0, 0 }, { t.compW, t.compH } };
    rBeginRP(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
    const bool drew = CallPassRecord(cmd, ours, t.compW, t.compH, borrowed);
    rEndRP(cmd);
    if (borrowed) CallGiveBack(cmd);
    tb.ours = false;
    RestoreGameState(cmd);
    if (drew) g_statDrew.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(g_passMu);
        auto& passes = g_slotPasses[t.slot];
        if (t.compPass >= 0 && (size_t)t.compPass < passes.size()) passes[(size_t)t.compPass].marks |= kMarkOver;
    }
    static bool s_said = false;
    if (drew && !s_said && g_log) { s_said = true; g_log("in-frame: markers recorded over the scene image ahead of an interface drawn apart, %ux%u, scene depth lent %d", t.compW, t.compH, borrowed ? 1 : 0); }
}

bool SceneIsFinished(const VkFormat* colours, const VkAttachmentLoadOp* loads, std::uint32_t nc, VkFormat depth,
                     std::uint32_t w, std::uint32_t h) {
    const unsigned tw = g_targetW.load(), th = g_targetH.load();
    // about to begin: the interface pass (8 bit, keeps its contents, client size) ...
    if (nc != 1 || colours[0] != VK_FORMAT_R8G8B8A8_UNORM || loads[0] != VK_ATTACHMENT_LOAD_OP_LOAD || depth == VK_FORMAT_UNDEFINED) return false;
    if (!tw || w != tw || h != th) return false;
    // ... straight after the last full screen pass on the scene image
    return t.prevFb && t.prevColours == 1 && t.prevColour == VK_FORMAT_R16G16B16A16_SFLOAT && !t.prevDepth &&
           t.prevW == w && t.prevH == h && t.prevDraws == 1;
}

void DrawUnderInterface(VkCommandBuffer cmd, std::uint32_t w, std::uint32_t h) {
    if (!fCmdClearAttachments || !fDestroyFramebuffer || !rCreateRenderPass || !rCreateFramebuffer || !rBeginRP || !rEndRP) return;
    VkImageView view = VK_NULL_HANDLE; VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED; VkRenderPass ours = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lk(g_mapMu);
        auto fb = g_fbs.find(t.prevFb); auto rp = g_rps.find(t.prevRp);
        if (fb == g_fbs.end() || rp == g_rps.end() || fb->second.views.size() != 1 || rp->second.finals.size() != 1) return;
        view = fb->second.views[0]; layout = rp->second.finals[0];
        if (!view || layout == VK_IMAGE_LAYOUT_UNDEFINED) return;
        for (const auto& p : g_trialPasses) if (p.layout == layout) ours = p.rp;
    }
    if (!ours) {
        // keeps what the game drew, and hands the image back in the layout the game left it in
        VkAttachmentDescription att{};
        att.format = VK_FORMAT_R16G16B16A16_SFLOAT; att.samples = VK_SAMPLE_COUNT_1_BIT;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att.initialLayout = layout; att.finalLayout = layout;
        VkAttachmentReference ref{ 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
        VkSubpassDescription sub{}; sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sub.colorAttachmentCount = 1; sub.pColorAttachments = &ref;
        VkRenderPassCreateInfo ci{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
        ci.attachmentCount = 1; ci.pAttachments = &att; ci.subpassCount = 1; ci.pSubpasses = &sub;
        if (rCreateRenderPass(g_dev, &ci, nullptr, &ours) != VK_SUCCESS || !ours) return;
        std::lock_guard<std::mutex> lk(g_mapMu);
        g_trialPasses.push_back({ layout, ours });
    }
    VkFramebufferCreateInfo fi{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
    fi.renderPass = ours; fi.attachmentCount = 1; fi.pAttachments = &view; fi.width = w; fi.height = h; fi.layers = 1;
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (rCreateFramebuffer(g_dev, &fi, nullptr, &fb) != VK_SUCCESS || !fb) return;
    { std::lock_guard<std::mutex> lk(g_mapMu); g_retired.push_back({ fb, g_frame.load(std::memory_order_relaxed) }); }

    if (g_sceneRecorder) {
        // the markers themselves; whatever that binds goes through these hooks too and must not be taken for the game's
        tb.ours = true;
        bool drew = false;
        drew = CallRecorder(cmd, ours, fb, w, h);
        tb.ours = false;
        if (drew) RestoreGameState(cmd);
        static bool s_saidDraw = false;
        if (drew && !s_saidDraw && g_log) { s_saidDraw = true; g_log("in-frame: markers recorded ahead of the interface pass, %ux%u, image layout %d", w, h, (int)layout); }
        return;
    }
    VkRenderPassBeginInfo bi{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    bi.renderPass = ours; bi.framebuffer = fb; bi.renderArea = { { 0, 0 }, { w, h } };
    rBeginRP(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
    // a square a fifth of the view high, in the middle, and one in the bottom left corner where the
    // game keeps part of its interface: the first must show, the second must be covered by the game
    const std::uint32_t side = h / 5;
    VkClearAttachment what{}; what.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; what.colorAttachment = 0;
    what.clearValue.color.float32[0] = 1.0f; what.clearValue.color.float32[1] = 0.0f; what.clearValue.color.float32[2] = 1.0f; what.clearValue.color.float32[3] = 1.0f;
    VkClearRect where[2]{};
    where[0].rect = { { (std::int32_t)(w / 2 - side / 2), (std::int32_t)(h / 2 - side / 2) }, { side, side } }; where[0].layerCount = 1;
    where[1].rect = { { 0, (std::int32_t)(h - side) }, { side * 2, side } }; where[1].layerCount = 1;
    fCmdClearAttachments(cmd, 1, &what, 2, where);
    rEndRP(cmd);
    static bool s_said = false;
    if (!s_said && g_log) { s_said = true; g_log("in-frame trial: drew into the finished scene %ux%u (image layout %d) ahead of the interface pass", w, h, (int)layout); }
}

void VKAPI_CALL HookBeginRP(VkCommandBuffer cmd, const VkRenderPassBeginInfo* info, VkSubpassContents contents) {
    if (info) {
        VkFormat colors[8]; VkAttachmentLoadOp loads[8]; std::uint32_t nc, w, h;
        VkFormat depth; VkAttachmentLoadOp dload; VkImage dimg; VkImageLayout dfinal;
        FromRenderPass(info, colors, loads, nc, depth, dload, dimg, dfinal, w, h);
        if (t.compOpen && cmd == t.compCmd && !InterfaceShaped(colors, loads, nc, depth, dimg, w, h)) DrawOverComposite(cmd);
        t.inject = false;
        t.curColourImg = ColourImageOf(info->framebuffer, info->renderPass);
        const bool trial = g_inFrameTrial.load(std::memory_order_relaxed);
        if (trial && OnSceneDepth(dimg, w, h)) t.sceneSeenFrame = g_frame.load(std::memory_order_relaxed);
        if (trial && IsScenePass(colors, nc, dimg, w, h)) ScenePassBegins();
        if (trial) {
            const int where = g_where.load(std::memory_order_relaxed);
            // Inside the interface pass: the pass is recognised on its own terms. Into the finished
            // scene ahead of it: that one draws into the pass before, so it still has to be the
            // post-processed scene image and keeps the stricter test.
            if (where == 1) { if (InterfacePassBegins(colors, loads, nc, depth, dimg, w, h)) ArmInterfacePass(cmd, dimg, info->framebuffer, info->renderPass, w, h); }
            else if (where == 0) { if (SceneIsFinished(colors, loads, nc, depth, w, h)) DrawUnderInterface(cmd, w, h); }
        }
        t.curFb = info->framebuffer; t.curRp = info->renderPass; t.curColour = nc ? colors[0] : VK_FORMAT_UNDEFINED;
        t.curColours = nc; t.curW = w; t.curH = h; t.curDepth = depth != VK_FORMAT_UNDEFINED;
        t.pass = BeginPass(cmd, "renderpass", w, h, colors, loads, nc, depth, dload, dimg, dfinal);
        t.inPass = true;
    }
    rBeginRP(cmd, info, contents);
}
void VKAPI_CALL HookBeginRP2(VkCommandBuffer cmd, const VkRenderPassBeginInfo* info, const VkSubpassBeginInfo* sb) {
    if (info) {
        VkFormat colors[8]; VkAttachmentLoadOp loads[8]; std::uint32_t nc, w, h;
        VkFormat depth; VkAttachmentLoadOp dload; VkImage dimg; VkImageLayout dfinal;
        FromRenderPass(info, colors, loads, nc, depth, dload, dimg, dfinal, w, h);
        if (t.compOpen && cmd == t.compCmd && !InterfaceShaped(colors, loads, nc, depth, dimg, w, h)) DrawOverComposite(cmd);
        t.inject = false;
        t.curColourImg = ColourImageOf(info->framebuffer, info->renderPass);
        const bool trial = g_inFrameTrial.load(std::memory_order_relaxed);
        if (trial && OnSceneDepth(dimg, w, h)) t.sceneSeenFrame = g_frame.load(std::memory_order_relaxed);
        if (trial && IsScenePass(colors, nc, dimg, w, h)) ScenePassBegins();
        if (trial) {
            const int where = g_where.load(std::memory_order_relaxed);
            // Inside the interface pass: the pass is recognised on its own terms. Into the finished
            // scene ahead of it: that one draws into the pass before, so it still has to be the
            // post-processed scene image and keeps the stricter test.
            if (where == 1) { if (InterfacePassBegins(colors, loads, nc, depth, dimg, w, h)) ArmInterfacePass(cmd, dimg, info->framebuffer, info->renderPass, w, h); }
            else if (where == 0) { if (SceneIsFinished(colors, loads, nc, depth, w, h)) DrawUnderInterface(cmd, w, h); }
        }
        t.curFb = info->framebuffer; t.curRp = info->renderPass; t.curColour = nc ? colors[0] : VK_FORMAT_UNDEFINED;
        t.curColours = nc; t.curW = w; t.curH = h; t.curDepth = depth != VK_FORMAT_UNDEFINED;
        t.pass = BeginPass(cmd, "renderpass2", w, h, colors, loads, nc, depth, dload, dimg, dfinal);
        t.inPass = true;
    }
    rBeginRP2(cmd, info, sb);
}
void VKAPI_CALL HookBeginRendering(VkCommandBuffer cmd, const VkRenderingInfo* info) {
    if (t.compOpen && cmd == t.compCmd) DrawOverComposite(cmd);
    if (info) {
        VkFormat colors[8]; VkAttachmentLoadOp loads[8]; std::uint32_t nc = 0;
        VkFormat depth = VK_FORMAT_UNDEFINED; VkAttachmentLoadOp dload = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        VkImage dimg = VK_NULL_HANDLE; VkImageLayout dfinal = VK_IMAGE_LAYOUT_UNDEFINED;
        {
            std::lock_guard<std::mutex> lk(g_mapMu);
            for (std::uint32_t i = 0; i < info->colorAttachmentCount && nc < 8; ++i) {
                auto v = g_views.find(info->pColorAttachments[i].imageView);
                colors[nc] = v != g_views.end() ? v->second.fmt : VK_FORMAT_UNDEFINED;
                loads[nc] = info->pColorAttachments[i].loadOp; ++nc;
            }
            if (info->pDepthAttachment && info->pDepthAttachment->imageView) {
                auto v = g_views.find(info->pDepthAttachment->imageView);
                depth = v != g_views.end() ? v->second.fmt : VK_FORMAT_D32_SFLOAT;
                if (v != g_views.end()) dimg = v->second.image;
                dload = info->pDepthAttachment->loadOp;
                dfinal = info->pDepthAttachment->imageLayout;
            }
        }
        t.pass = BeginPass(cmd, "rendering", info->renderArea.extent.width, info->renderArea.extent.height, colors, loads, nc, depth, dload, dimg, dfinal);
        t.inPass = true;
    }
    rBeginRendering(cmd, info);
}
void VKAPI_CALL HookEndRP(VkCommandBuffer cmd) { t.inject = false; int slot = t.slot; int q = EndPass(); rEndRP(cmd); InterfacePassEnded(cmd); CloseQuery(cmd, slot, q); }
void VKAPI_CALL HookEndRP2(VkCommandBuffer cmd, const VkSubpassEndInfo* e) { t.inject = false; int slot = t.slot; int q = EndPass(); rEndRP2(cmd, e); InterfacePassEnded(cmd); CloseQuery(cmd, slot, q); }
void VKAPI_CALL HookEndRendering(VkCommandBuffer cmd) { int slot = t.slot; int q = EndPass(); rEndRendering(cmd); CloseQuery(cmd, slot, q); }
// A command buffer that ends right after an interface-shaped pass without the interface: the markers
// go over that pass's image here, while the buffer is still open.
VkResult VKAPI_CALL HookEndCommandBuffer(VkCommandBuffer cmd) {
    if (t.compOpen && cmd == t.compCmd) DrawOverComposite(cmd);
    return rEndCommandBuffer(cmd);
}

void VKAPI_CALL HookBindPipeline(VkCommandBuffer cmd, VkPipelineBindPoint bp, VkPipeline pipe) {
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS) {
        if (Bound* g = GameState(cmd)) g->pipeline = pipe;
        bool depth = false;
        if (g_hide.load(std::memory_order_relaxed)) {
            std::lock_guard<std::mutex> lk(g_mapMu);
            depth = g_depthPipes.count(pipe) != 0;
        }
        t.skip = depth;
        if (ProbeNear()) {
            std::lock_guard<std::mutex> lk(g_mapMu);
            auto it = g_pipeDepth.find(pipe);
            t.depth = it == g_pipeDepth.end() ? 0 : it->second;
            auto fi = g_pipeFrag.find(pipe); t.frag = fi == g_pipeFrag.end() ? VK_NULL_HANDLE : fi->second;
        }
    }
    rBindPipeline(cmd, bp, pipe);
}

// A draw in an armed pass: a full-screen quad copies the finished scene in; the first batch after
// such a copy, into the same image, is where the interface starts and the markers go.
void BeforeGameDraw(VkCommandBuffer c, std::uint32_t count) {
    if (tb.ours) return;
    if (t.firstAllCount < 6) t.firstAll[t.firstAllCount++] = count;
    if (!t.inject) return;
    const unsigned f = g_frame.load(std::memory_order_relaxed);
    if (count <= kSceneCopyMaxVerts) { t.copyImg = t.curColourImg; t.copyFrame = f; t.passMarks |= kMarkCopy; return; }
    if (t.copyFrame == f && t.copyImg == t.curColourImg) InjectInPass(c);
}
void VKAPI_CALL HookDraw(VkCommandBuffer c, std::uint32_t a, std::uint32_t b, std::uint32_t d, std::uint32_t e) { BeforeGameDraw(c, a); if (t.skip) { ++t.skipped; return; } ++t.draws; TallyDepth(a); rDraw(c, a, b, d, e); }
void VKAPI_CALL HookDrawIndexed(VkCommandBuffer c, std::uint32_t a, std::uint32_t b, std::uint32_t d, std::int32_t e, std::uint32_t f) { BeforeGameDraw(c, a); if (t.skip) { ++t.skipped; return; } ++t.draws; TallyDepth(a); rDrawIndexed(c, a, b, d, e, f); }
void VKAPI_CALL HookDrawIndirect(VkCommandBuffer c, VkBuffer b, VkDeviceSize o, std::uint32_t n, std::uint32_t s) { if (t.skip) { ++t.skipped; return; } ++t.indirect; TallyDepth(); rDrawIndirect(c, b, o, n, s); }
void VKAPI_CALL HookDrawIndexedIndirect(VkCommandBuffer c, VkBuffer b, VkDeviceSize o, std::uint32_t n, std::uint32_t s) { if (t.skip) { ++t.skipped; return; } ++t.indirect; TallyDepth(); rDrawIndexedIndirect(c, b, o, n, s); }
void VKAPI_CALL HookDrawIndirectCount(VkCommandBuffer c, VkBuffer b, VkDeviceSize o, VkBuffer cb, VkDeviceSize co, std::uint32_t m, std::uint32_t s) { if (t.skip) { ++t.skipped; return; } ++t.indirect; TallyDepth(); rDrawIndirectCount(c, b, o, cb, co, m, s); }
void VKAPI_CALL HookDrawIndexedIndirectCount(VkCommandBuffer c, VkBuffer b, VkDeviceSize o, VkBuffer cb, VkDeviceSize co, std::uint32_t m, std::uint32_t s) { if (t.skip) { ++t.skipped; return; } ++t.indirect; TallyDepth(); rDrawIndexedIndirectCount(c, b, o, cb, co, m, s); }
void VKAPI_CALL HookDispatch(VkCommandBuffer c, std::uint32_t x, std::uint32_t y, std::uint32_t z) { if (t.inPass) ++t.dispatch; else g_dispatchOutside.fetch_add(1, std::memory_order_relaxed); rDispatch(c, x, y, z); }
void VKAPI_CALL HookDispatchIndirect(VkCommandBuffer c, VkBuffer b, VkDeviceSize o) { if (t.inPass) ++t.dispatch; else g_dispatchOutside.fetch_add(1, std::memory_order_relaxed); rDispatchIndirect(c, b, o); }

VkResult VKAPI_CALL HookCreateGraphicsPipelines(VkDevice dev, VkPipelineCache cache, std::uint32_t n, const VkGraphicsPipelineCreateInfo* infos, const VkAllocationCallbacks* a, VkPipeline* out) {
    VkResult r = rCreateGraphicsPipelines(dev, cache, n, infos, a, out);
    if (r == VK_SUCCESS && infos && out) {
        std::lock_guard<std::mutex> lk(g_mapMu);
        for (std::uint32_t i = 0; i < n; ++i) {
            const auto& ci = infos[i];
            bool depth = ci.pDepthStencilState && (ci.pDepthStencilState->depthTestEnable || ci.pDepthStencilState->depthWriteEnable);
            bool dyn = false;
            if (ci.pDynamicState)
                for (std::uint32_t d = 0; d < ci.pDynamicState->dynamicStateCount; ++d)
                    if (ci.pDynamicState->pDynamicStates[d] == VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE) dyn = true;
            if (depth) g_depthPipes.insert(out[i]);
            if (const auto* ds = ci.pDepthStencilState)
                g_pipeDepth[out[i]] = (std::uint8_t)((ds->depthTestEnable ? 1 : 0) | (ds->depthWriteEnable ? 2 : 0) | (((unsigned)ds->depthCompareOp & 7u) << 2));
            if (dyn) g_dynDepthPipes.insert(out[i]);
            for (std::uint32_t st = 0; ci.pStages && st < ci.stageCount; ++st)
                if (ci.pStages[st].stage == VK_SHADER_STAGE_FRAGMENT_BIT) g_pipeFrag[out[i]] = ci.pStages[st].module;
        }
    }
    return r;
}
void VKAPI_CALL HookDestroyPipeline(VkDevice dev, VkPipeline p, const VkAllocationCallbacks* a) {
    { std::lock_guard<std::mutex> lk(g_mapMu); g_depthPipes.erase(p); g_dynDepthPipes.erase(p); g_pipeDepth.erase(p); g_pipeFrag.erase(p); }
    rDestroyPipeline(dev, p, a);
}
VkResult VKAPI_CALL HookCreateRenderPass(VkDevice dev, const VkRenderPassCreateInfo* ci, const VkAllocationCallbacks* a, VkRenderPass* out) {
    VkResult r = rCreateRenderPass(dev, ci, a, out);
    if (r == VK_SUCCESS && ci && out) {
        RpInfo info;
        for (std::uint32_t i = 0; i < ci->attachmentCount; ++i) {
            info.fmts.push_back(ci->pAttachments[i].format); info.loads.push_back(ci->pAttachments[i].loadOp);
            info.finals.push_back(ci->pAttachments[i].finalLayout); info.samples.push_back(ci->pAttachments[i].samples);
        }
        std::lock_guard<std::mutex> lk(g_mapMu); g_rps[*out] = info;
    }
    return r;
}
VkResult VKAPI_CALL HookCreateRenderPass2(VkDevice dev, const VkRenderPassCreateInfo2* ci, const VkAllocationCallbacks* a, VkRenderPass* out) {
    VkResult r = rCreateRenderPass2(dev, ci, a, out);
    if (r == VK_SUCCESS && ci && out) {
        RpInfo info;
        for (std::uint32_t i = 0; i < ci->attachmentCount; ++i) {
            info.fmts.push_back(ci->pAttachments[i].format); info.loads.push_back(ci->pAttachments[i].loadOp);
            info.finals.push_back(ci->pAttachments[i].finalLayout); info.samples.push_back(ci->pAttachments[i].samples);
        }
        std::lock_guard<std::mutex> lk(g_mapMu); g_rps[*out] = info;
    }
    return r;
}
VkResult VKAPI_CALL HookCreateFramebuffer(VkDevice dev, const VkFramebufferCreateInfo* ci, const VkAllocationCallbacks* a, VkFramebuffer* out) {
    VkResult r = rCreateFramebuffer(dev, ci, a, out);
    if (r == VK_SUCCESS && ci && out) {
        FbInfo info; info.rp = ci->renderPass; info.w = ci->width; info.h = ci->height;
        if (ci->pAttachments) for (std::uint32_t i = 0; i < ci->attachmentCount; ++i) info.views.push_back(ci->pAttachments[i]);
        std::lock_guard<std::mutex> lk(g_mapMu); g_fbs[*out] = info;
    }
    return r;
}
VkResult VKAPI_CALL HookCreateImageView(VkDevice dev, const VkImageViewCreateInfo* ci, const VkAllocationCallbacks* a, VkImageView* out) {
    VkResult r = rCreateImageView(dev, ci, a, out);
    if (r == VK_SUCCESS && ci && out) {
        std::lock_guard<std::mutex> lk(g_mapMu);
        g_views[*out] = { ci->image, ci->format, ci->subresourceRange.aspectMask };
        if (g_views.size() > 65536) g_views.clear();
    }
    return r;
}
void Tally(std::vector<ResStat>& v, std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d) {
    for (auto& s : v) if (s.key[0] == a && s.key[1] == b && s.key[2] == c && s.key[3] == d) { ++s.count; return; }
    if (v.size() < 64) v.push_back({ { a, b, c, d }, 1 });
}
VkResult VKAPI_CALL HookCreateImage(VkDevice dev, const VkImageCreateInfo* ci, const VkAllocationCallbacks* a, VkImage* out) {
    VkResult r = rCreateImage(dev, ci, a, out);
    if (r == VK_SUCCESS && ci) {
        g_imageTotal.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lk(g_mapMu);
        Tally(g_images, (std::uint32_t)ci->format, ci->usage, ci->extent.width, ci->extent.height);
        if (out && *out) {
            g_imageInfo[*out] = { ci->usage, ci->samples, ci->flags, ci->extent.width, ci->extent.height, ci->mipLevels, ci->arrayLayers };
            if (g_imageInfo.size() > 65536) g_imageInfo.clear();
        }
    }
    return r;
}
void VKAPI_CALL HookDestroyImage(VkDevice dev, VkImage img, const VkAllocationCallbacks* a) {
    if (img) {
        { std::lock_guard<std::mutex> lk(g_mapMu); g_imageInfo.erase(img); }
        {
            std::lock_guard<std::mutex> lk(g_passMu);
            if (g_sceneImg == img) { g_sceneImg = VK_NULL_HANDLE; g_sceneLayout = VK_IMAGE_LAYOUT_UNDEFINED; }
            if (g_actorImg == img) { g_actorImg = VK_NULL_HANDLE; g_actorLayout = VK_IMAGE_LAYOUT_UNDEFINED; g_actorActive = false; }
        }
        if (g_imageDestroyed) g_imageDestroyed(img);
    }
    rDestroyImage(dev, img, a);
}
VkResult VKAPI_CALL HookCreateBuffer(VkDevice dev, const VkBufferCreateInfo* ci, const VkAllocationCallbacks* a, VkBuffer* out) {
    VkResult r = rCreateBuffer(dev, ci, a, out);
    if (r == VK_SUCCESS && ci) {
        g_bufferTotal.fetch_add(1, std::memory_order_relaxed);
        std::uint32_t bucket = 0; VkDeviceSize s = ci->size; while (s > 1) { s >>= 1; ++bucket; }
        std::lock_guard<std::mutex> lk(g_mapMu);
        Tally(g_buffers, ci->usage, bucket, 0, 0);
    }
    return r;
}

// Only this thread is handed to the transaction. Suspending every other thread for it, as was done
// here before, deadlocks: the transaction allocates, and a thread that was suspended while it held
// the heap lock never lets go of it, so the game froze for good with most of its threads asleep.
// What that leaves is a small window, not none. These hooks go in from the worker once it has seen
// the device, when the game may already be drawing, so a game thread can be inside one of the
// patched functions (a vkCmd* call, most likely) while its first bytes are rewritten. They come out
// in vkDestroyDevice, when the game has stopped using the device, or from the worker when it moves
// to another device.
void UpdateThisThread() { DetourUpdateThread(GetCurrentThread()); }

struct HookDef { void** real; void* hook; const char* name; bool required; };
HookDef g_defs[] = {
    { (void**)&rBeginRP, (void*)HookBeginRP, "vkCmdBeginRenderPass", true },
    { (void**)&rBeginRP2, (void*)HookBeginRP2, "vkCmdBeginRenderPass2", false },
    { (void**)&rBeginRendering, (void*)HookBeginRendering, "vkCmdBeginRendering", false },
    { (void**)&rEndRP, (void*)HookEndRP, "vkCmdEndRenderPass", true },
    { (void**)&rEndRP2, (void*)HookEndRP2, "vkCmdEndRenderPass2", false },
    { (void**)&rEndRendering, (void*)HookEndRendering, "vkCmdEndRendering", false },
    { (void**)&rDraw, (void*)HookDraw, "vkCmdDraw", true },
    { (void**)&rDrawIndexed, (void*)HookDrawIndexed, "vkCmdDrawIndexed", true },
    { (void**)&rDrawIndirect, (void*)HookDrawIndirect, "vkCmdDrawIndirect", true },
    { (void**)&rDrawIndexedIndirect, (void*)HookDrawIndexedIndirect, "vkCmdDrawIndexedIndirect", true },
    { (void**)&rDrawIndirectCount, (void*)HookDrawIndirectCount, "vkCmdDrawIndirectCount", false },
    { (void**)&rDrawIndexedIndirectCount, (void*)HookDrawIndexedIndirectCount, "vkCmdDrawIndexedIndirectCount", false },
    { (void**)&rDispatch, (void*)HookDispatch, "vkCmdDispatch", true },
    { (void**)&rDispatchIndirect, (void*)HookDispatchIndirect, "vkCmdDispatchIndirect", true },
    { (void**)&rBindPipeline, (void*)HookBindPipeline, "vkCmdBindPipeline", true },
    { (void**)&rCreateGraphicsPipelines, (void*)HookCreateGraphicsPipelines, "vkCreateGraphicsPipelines", true },
    { (void**)&rDestroyPipeline, (void*)HookDestroyPipeline, "vkDestroyPipeline", true },
    { (void**)&rCreateRenderPass, (void*)HookCreateRenderPass, "vkCreateRenderPass", true },
    { (void**)&rCreateRenderPass2, (void*)HookCreateRenderPass2, "vkCreateRenderPass2", false },
    { (void**)&rCreateFramebuffer, (void*)HookCreateFramebuffer, "vkCreateFramebuffer", true },
    { (void**)&rCreateImageView, (void*)HookCreateImageView, "vkCreateImageView", true },
    { (void**)&rCreateImage, (void*)HookCreateImage, "vkCreateImage", true },
    { (void**)&rDestroyImage, (void*)HookDestroyImage, "vkDestroyImage", true },
    { (void**)&rCreateBuffer, (void*)HookCreateBuffer, "vkCreateBuffer", true },
    { (void**)&rBindDescriptorSets, (void*)HookBindDescriptorSets, "vkCmdBindDescriptorSets", false },
    { (void**)&rBindVertexBuffers, (void*)HookBindVertexBuffers, "vkCmdBindVertexBuffers", false },
    { (void**)&rBindIndexBuffer, (void*)HookBindIndexBuffer, "vkCmdBindIndexBuffer", false },
    { (void**)&rSetViewport, (void*)HookSetViewport, "vkCmdSetViewport", false },
    { (void**)&rSetScissor, (void*)HookSetScissor, "vkCmdSetScissor", false },
    { (void**)&rPushConstants, (void*)HookPushConstants, "vkCmdPushConstants", false },
    { (void**)&rBeginCommandBuffer, (void*)HookBeginCommandBuffer, "vkBeginCommandBuffer", false },
    { (void**)&rEndCommandBuffer, (void*)HookEndCommandBuffer, "vkEndCommandBuffer", false },
};

void CreateShare() {
    static std::uint32_t s_gen = 0;
    rtx::ipc::RebindIfStale(s_gen, g_share, g_shareMap);
    if (g_share) return;
    wchar_t name[rtx::ipc::kNameChars];
    rtx::gputime::MakeSectionName(GetCurrentProcessId(), name);
    g_shareMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, (DWORD)sizeof(rtx::gputime::Share), name);
    if (!g_shareMap) return;
    g_share = reinterpret_cast<rtx::gputime::Share*>(MapViewOfFile(g_shareMap, FILE_MAP_WRITE, 0, 0, sizeof(rtx::gputime::Share)));
    if (!g_share) { CloseHandle(g_shareMap); g_shareMap = nullptr; return; }
    g_share->version = rtx::gputime::kVersion; g_share->pid = GetCurrentProcessId();
    g_share->seq = 0; g_share->count = 0; g_share->frame = 0;
    g_share->magic = rtx::gputime::kMagic;
}

void PublishTimings(const std::vector<Pass>& passes, const std::uint64_t* results, bool haveResults, unsigned frame) {
    // Device init is the only other caller, so without this the section would
    // never be re-created after a session change. Costs a pointer test a frame.
    CreateShare();
    if (!g_share) return;
    std::uint32_t s = g_share->seq + 1;
    g_share->seq = s; MemoryBarrier();
    std::uint32_t n = 0;
    std::uint64_t first = ~0ull, last = 0;
    for (const auto& p : passes) {
        if (n >= rtx::gputime::kMaxPasses) break;
        rtx::gputime::Pass& o = g_share->passes[n];
        std::memcpy(o.desc, p.desc, sizeof(o.desc));
        o.draws = p.draws + p.indirect;
        o.us = 0;
        if (haveResults && p.query >= 0) {
            const std::uint64_t b = results[(size_t)p.query * 4 + 0], ba = results[(size_t)p.query * 4 + 1];
            const std::uint64_t e = results[(size_t)p.query * 4 + 2], ea = results[(size_t)p.query * 4 + 3];
            if (ba && ea && e >= b) {
                o.us = (std::uint32_t)((double)(e - b) * (double)g_tsPeriod / 1000.0);
                if (b < first) first = b;
                if (e > last) last = e;
            }
        }
        ++n;
    }
    g_share->count = n;
    g_share->frame = frame;
    g_share->frame_us = g_frameUs;
    g_share->total_us = (last > first) ? (std::uint32_t)((double)(last - first) * (double)g_tsPeriod / 1000.0) : 0;
    MemoryBarrier(); g_share->seq = s + 1;
}

}  // namespace

bool Attach(VkDevice dev, PFN_vkGetDeviceProcAddr gdpa, float timestampPeriodNs,
            void (*log)(const char*, ...), void (*imageDestroyed)(VkImage)) {
    if (g_attached) return true;
    g_log = log; g_imageDestroyed = imageDestroyed; g_dev = dev;
    g_tsPeriod = timestampPeriodNs > 0.f ? timestampPeriodNs : 1.0f;
    for (auto& d : g_defs) {
        *d.real = (void*)gdpa(dev, d.name);
        if (!*d.real && d.required) { if (g_log) g_log("probe: %s missing", d.name); return false; }
    }
    fCreateQueryPool     = (PFN_vkCreateQueryPool)gdpa(dev, "vkCreateQueryPool");
    fDestroyQueryPool    = (PFN_vkDestroyQueryPool)gdpa(dev, "vkDestroyQueryPool");
    fGetQueryPoolResults = (PFN_vkGetQueryPoolResults)gdpa(dev, "vkGetQueryPoolResults");
    fCmdClearAttachments = (PFN_vkCmdClearAttachments)gdpa(dev, "vkCmdClearAttachments");
    fDestroyFramebuffer = (PFN_vkDestroyFramebuffer)gdpa(dev, "vkDestroyFramebuffer");
    fDestroyRenderPass = (PFN_vkDestroyRenderPass)gdpa(dev, "vkDestroyRenderPass");
    fCmdResetQueryPool   = (PFN_vkCmdResetQueryPool)gdpa(dev, "vkCmdResetQueryPool");
    fCmdWriteTimestamp   = (PFN_vkCmdWriteTimestamp)gdpa(dev, "vkCmdWriteTimestamp");
    fResetQueryPool      = (PFN_vkResetQueryPool)gdpa(dev, "vkResetQueryPool");
    if (!fResetQueryPool) fResetQueryPool = (PFN_vkResetQueryPool)gdpa(dev, "vkResetQueryPoolEXT");
    if (fCreateQueryPool && fGetQueryPoolResults && fCmdResetQueryPool && fCmdWriteTimestamp) {
        for (int i = 0; i < kSlots; ++i) {
            VkQueryPoolCreateInfo qi{ VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
            qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = kMaxPairs * 2;
            if (fCreateQueryPool(dev, &qi, nullptr, &g_pools[i]) != VK_SUCCESS) { g_pools[i] = VK_NULL_HANDLE; break; }
        }
    }
    CreateShare();

    DetourTransactionBegin();
    UpdateThisThread();
    for (auto& d : g_defs) if (*d.real) DetourAttach(d.real, d.hook);
    LONG rc = DetourTransactionCommit();
    if (rc != NO_ERROR) { if (g_log) g_log("probe: attach failed (%ld)", rc); return false; }
    g_attached = true;
    if (g_log) g_log("probe: draw hooks attached (dynamic rendering %s, renderpass2 %s, timestamps %s, period %.3f ns)",
                     rBeginRendering ? "yes" : "no", rBeginRP2 ? "yes" : "no", g_pools[0] ? "yes" : "no", (double)g_tsPeriod);
    return true;
}

void Detach() {
    if (!g_attached) return;
    DetourTransactionBegin();
    UpdateThisThread();
    for (auto& d : g_defs) if (*d.real) DetourDetach(d.real, d.hook);
    DetourTransactionCommit();
    g_attached = false;
    for (int i = 0; i < kSlots; ++i) {
        if (g_pools[i] && fDestroyQueryPool) fDestroyQueryPool(g_dev, g_pools[i], nullptr);
        g_pools[i] = VK_NULL_HANDLE; g_poolReady[i].store(false);
    }
    std::lock_guard<std::mutex> lk(g_mapMu);
    g_views.clear(); g_rps.clear(); g_fbs.clear(); g_depthPipes.clear(); g_dynDepthPipes.clear();
    g_sceneImg = VK_NULL_HANDLE; g_actorImg = VK_NULL_HANDLE; g_actorActive = false;
}

void SetTargetExtent(unsigned w, unsigned h) { g_targetW.store(w); g_targetH.store(h); }
void SetHideScene(bool on) { g_hide.store(on, std::memory_order_relaxed); }
void SetInFrameTrial(bool on) { g_inFrameTrial.store(on, std::memory_order_relaxed); }
void SetSceneRecorder(bool (*recorder)(VkCommandBuffer, VkRenderPass, VkFramebuffer, std::uint32_t, std::uint32_t, unsigned)) { g_sceneRecorder = recorder; }
void SetPassRecorder(const PassRecorder& r) { g_passRecorder = r; }
bool HideSceneAvailable() { return g_attached; }
void RequestProbe() { g_probeNext.store(true); }

bool LookupImage(VkImage img, ImageInfo* out) {
    std::lock_guard<std::mutex> lk(g_mapMu);
    auto it = g_imageInfo.find(img);
    if (it == g_imageInfo.end()) return false;
    *out = it->second;
    return true;
}

bool DepthAttachmentSamples(VkImage img, VkSampleCountFlagBits* out) {
    std::lock_guard<std::mutex> lk(g_mapMu);
    auto it = g_depthAttachSamples.find(img);
    if (it == g_depthAttachSamples.end()) return false;
    *out = it->second;
    return true;
}

bool ActorDepth(VkImage* img, VkFormat* fmt, VkImageLayout* layout) {
    std::lock_guard<std::mutex> lk(g_passMu);
    if (!g_actorImg) return false;
    *img = g_actorImg; *fmt = g_actorFmt; *layout = g_actorLayout;
    return true;
}

bool ActorDepthActive() {
    std::lock_guard<std::mutex> lk(g_passMu);
    return g_actorImg && g_actorActive;
}

bool SceneDepth(VkImage* img, VkFormat* fmt, VkImageLayout* layout) {
    std::lock_guard<std::mutex> lk(g_passMu);
    if (!g_sceneImg) return false;
    *img = g_sceneImg; *fmt = g_sceneFmt; *layout = g_sceneLayout;
    return true;
}

// FrameBegin already advanced g_slot to the slot the next frame records into; its pool was read
// there, so reset it here, ahead of that frame's submissions in queue order.
void OnOverlayCmd(VkCommandBuffer cmd) {
    if (!fCmdResetQueryPool || !g_timing.load(std::memory_order_relaxed)) return;
    const int next = g_slot.load(std::memory_order_relaxed);
    if (g_pools[next]) {
        fCmdResetQueryPool(cmd, g_pools[next], 0, kMaxPairs * 2);
        g_pairs[next].store(0, std::memory_order_relaxed);
        g_poolReady[next].store(true, std::memory_order_relaxed);
    }
}

void SetTimingEnabled(bool on) { g_timing.store(on); }

// The trial draws inside the interface pass with the normal view; nothing outside the module switches it.
void ApplyTrialSettings() {
    const int where = 1; const unsigned look = 0;
    if (g_where.exchange(where) != where && g_log) g_log("in-frame: drawing inside the interface pass");
    g_look.store(look, std::memory_order_relaxed);
    if (g_passRecorder.trial) g_passRecorder.trial(where, look);
}

// Present boundary: the frame just recorded becomes the current slot's completed list; the slot
// presented two frames ago has its timestamps read and published; recording moves to the next slot.
void FrameBegin() {
    const unsigned f = g_frame.fetch_add(1, std::memory_order_relaxed) + 1;
    if (f % 30 == 0 && g_inFrameTrial.load(std::memory_order_relaxed)) ApplyTrialSettings();
    if (f % 1800 == 0 && g_inFrameTrial.load(std::memory_order_relaxed) && g_log)
        g_log("in-frame: last 1800 frames, interface-shaped passes armed %u, injected in %u, markers drawn in %u, scene camera taken in %u",
              g_statArmed.exchange(0), g_statInjected.exchange(0), g_statDrew.exchange(0), g_statScene.exchange(0));
    if (fDestroyFramebuffer) {
        // the trial's framebuffers, once the GPU is sure to be done with them
        std::lock_guard<std::mutex> lk(g_mapMu);
        for (size_t i = 0; i < g_retired.size();) {
            if (f - g_retired[i].frame > 8) { fDestroyFramebuffer(g_dev, g_retired[i].fb, nullptr); g_retired[i] = g_retired.back(); g_retired.pop_back(); }
            else ++i;
        }
    }
    const ULONGLONG now = GetTickCount64();
    g_frameUs = g_lastPresentMs ? (unsigned)((now - g_lastPresentMs) * 1000) : 0;
    g_lastPresentMs = now;
    const int cur = g_slot.load(std::memory_order_relaxed);
    const int done = (cur + 1) % kSlots;   // recorded two presents ago; read before its pool is reset
    bool probe = g_probeNext.exchange(false) || f == 300 || f == 3000;

    std::vector<Pass> current, old;
    {
        std::lock_guard<std::mutex> lk(g_passMu);
        current = g_slotPasses[cur];
        old.swap(g_slotPasses[done]);
        // The fixed probe frames pass at the login screen. The world is a frame of dozens of passes:
        // once it has been up for a while, one more probe is taken of it.
        static unsigned s_worldSince = 0;
        if (current.size() >= 40) { if (!s_worldSince) s_worldSince = f; } else s_worldSince = 0;
        if (s_worldSince && !g_worldProbeAt.load() && f - s_worldSince == 600) g_worldProbeAt.store(f + 4);
        if (f == g_worldProbeAt.load() && f != 0) probe = true;
        // A world frame with another number of passes than the one before it (a hover outline, an
        // effect starting) is probed once in a while, so the log shows where the in-frame marks
        // went while the frame changed shape.
        static size_t s_prevPasses = 0; static unsigned s_shapeProbe = 0, s_shapeProbes = 0;
        if (current.size() >= 40 && s_prevPasses >= 40 && current.size() != s_prevPasses && f >= s_shapeProbe + 300 &&
            s_shapeProbes < 12 && g_inFrameTrial.load(std::memory_order_relaxed)) {
            s_shapeProbe = f; ++s_shapeProbes; g_probeNext.store(true);
            if (g_log) g_log("frame shape: %zu passes after %zu, probing the next frame", current.size(), s_prevPasses);
        }
        s_prevPasses = current.size();
        // Scene depth: the client-size depth image that the most drawing goes to, over every pass
        // that uses it. The scenery's pre-pass, its colour pass, the characters' colour pass and the
        // effects all share that one image; the interface pass has a depth image too, but only its
        // own few draws. Its layout is what the last pass using it left it in.
        const unsigned tw = g_targetW.load(), th = g_targetH.load();
        VkImage sceneImg = VK_NULL_HANDLE; unsigned sceneDraws = 0;
        for (size_t i = 0; i < current.size(); ++i) {
            const Pass& p = current[i];
            if (!p.depthImg || p.w != tw || p.h != th) continue;
            unsigned sum = 0;
            for (const auto& q : current) if (q.depthImg == p.depthImg && q.w == tw && q.h == th) sum += q.draws + q.skipped;
            if (sum > sceneDraws) { sceneDraws = sum; sceneImg = p.depthImg; }
        }
        const Pass* best = nullptr;
        if (sceneImg && sceneDraws >= 32)
            for (const auto& p : current) if (p.depthImg == sceneImg && p.w == tw && p.h == th) best = &p;
        if (best) {
            if (best->depthImg != g_sceneImg && g_log)
                g_log("scene depth image %p: %u draws over its passes, last %s", (void*)best->depthImg, sceneDraws, best->desc);
            g_sceneImg = best->depthImg; g_sceneFmt = best->depthFmt; g_sceneLayout = best->depthFinal;
        }
        else { g_sceneImg = VK_NULL_HANDLE; g_sceneLayout = VK_IMAGE_LAYOUT_UNDEFINED; }
        // The characters' depth: a client-size pass with no colour attachment, several draws, and a
        // depth image other than the scenery's. One-draw passes of that shape are depth copies.
        const Pass* actor = nullptr;
        if (best)
            for (const auto& p : current)
                if (p.depthImg && p.depthImg != best->depthImg && p.w == tw && p.h == th && p.draws + p.skipped >= 2 &&
                    std::strncmp(p.desc, "renderpass", 10) == 0 && std::strstr(p.desc, " [] D[") &&
                    (!actor || p.draws + p.skipped > actor->draws + actor->skipped)) actor = &p;
        if (actor) {
            if (actor->depthImg != g_actorImg && g_log)
                g_log("character depth image %p: %s (%u draws)", (void*)actor->depthImg, actor->desc, actor->draws + actor->skipped);
            g_actorImg = actor->depthImg; g_actorFmt = actor->depthFmt; g_actorLayout = actor->depthFinal;
            g_actorActive = true;
        }
        // A frame with fewer than two character draws (zooming, an empty screen) keeps the image: it is
        // only not used that frame. Dropping it made the compositor wait for the GPU to tear its view
        // down and build it again a moment later, every second or two while zooming.
        else g_actorActive = false;
    }

    static std::uint64_t results[kMaxPairs * 4];
    bool have = false;
    if (g_pools[done] && fGetQueryPoolResults && !old.empty()) {
        unsigned pairs = g_pairs[done].load(std::memory_order_relaxed);
        if (pairs > kMaxPairs) pairs = kMaxPairs;
        if (pairs) {
            VkResult r = fGetQueryPoolResults(g_dev, g_pools[done], 0, pairs * 2, sizeof(std::uint64_t) * 4 * pairs, results,
                                              sizeof(std::uint64_t) * 2, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
            have = (r == VK_SUCCESS || r == VK_NOT_READY);
        }
    }
    PublishTimings(old, results, have, f >= 2 ? f - 2 : 0);
    g_slot.store((cur + 1) % kSlots, std::memory_order_relaxed);

    unsigned outside = g_dispatchOutside.exchange(0);
    const int diagScene = g_diagScenePass.exchange(-1);
    const int diagIface = g_diagIfacePass.exchange(-1), diagIfaceDraw = g_diagIfaceDraw.exchange(-1);
    // Whenever the camera or the markers are taken at another pass than the frame before (a pass added
    // ahead of them renumbers it; a pass taken by mistake shows up by its description), the move is
    // logged and the next frame probed, a few times a session.
    {
        static int s_prev[3] = { -2, -2, -2 }; static unsigned s_lines = 0, s_probes = 0;
        const int now[3] = { diagScene, diagIface, diagIfaceDraw };
        if ((now[0] != s_prev[0] || now[1] != s_prev[1]) && current.size() >= 40 && g_log && s_lines < 80) {
            ++s_lines;
            const char* sceneDesc = (diagScene >= 0 && (size_t)diagScene < current.size()) ? current[diagScene].desc : "-";
            const char* ifaceDesc = (diagIface >= 0 && (size_t)diagIface < current.size()) ? current[diagIface].desc : "-";
            g_log("in-frame shift at frame %u (%zu passes): camera at pass %d -> %d [%s]; interface pass %d -> %d [%s] markers at draw %d -> %d",
                  f, current.size(), s_prev[0], now[0], sceneDesc, s_prev[1], now[1], ifaceDesc, s_prev[2], now[2]);
            if (s_probes < 4 && !probe) { ++s_probes; g_probeNext.store(true); }
        }
        for (int i = 0; i < 3; ++i) s_prev[i] = now[i];
    }
    // The interface section (from the first armed pass on) of a frame laid out differently from the
    // one before: where the scene copy went, where the markers went, and how, pass by pass.
    {
        static std::string s_prevSig; static unsigned s_lines = 0;
        size_t from = current.size();
        for (size_t i = 0; i < current.size(); ++i) if (current[i].marks & kMarkArmed) { from = i; break; }
        std::string sig;
        for (size_t i = from; i < current.size(); ++i) {
            char one[96];
            std::snprintf(one, sizeof(one), "%s|%u|%d;", current[i].desc, current[i].marks, current[i].injectAt);
            sig += one;
        }
        if (from < current.size() && sig != s_prevSig && g_log && s_lines < 400) {
            const bool first = s_prevSig.empty();
            s_prevSig = sig;
            if (!first) {
                g_log("in-frame layout at frame %u (%zu passes):", f, current.size());
                ++s_lines;
                for (size_t i = from; i < current.size() && s_lines < 400; ++i, ++s_lines) {
                    const Pass& p = current[i];
                    char sizes[64] = {};
                    for (unsigned k = 0; k < p.firstAllCount; ++k) { char n[16]; std::snprintf(n, sizeof(n), "%s%u", k ? "," : "", p.firstAll[k]); Cat(sizes, sizeof(sizes), n); }
                    g_log("  pass %zu: %s image %p draws %u first %s%s%s%s%s", i, p.desc, (void*)p.colourImg, p.draws, sizes,
                          (p.marks & kMarkArmed) ? " ARMED" : "", (p.marks & kMarkCopy) ? " SCENE-COPY" : "",
                          (p.marks & kMarkInjected) ? " MARKERS@" : "", (p.marks & kMarkOver) ? " MARKERS-OVER-AFTER" : "",
                          (p.marks & kMarkInjected) ? std::to_string(p.injectAt).c_str() : "");
                }
            }
        } else if (from < current.size()) s_prevSig = sig;
    }
    if (!probe || !g_log) return;
    size_t depthPipes, dynPipes, views, rps;
    std::vector<ResStat> images, buffers;
    {
        std::lock_guard<std::mutex> lk(g_mapMu);
        depthPipes = g_depthPipes.size(); dynPipes = g_dynDepthPipes.size(); views = g_views.size(); rps = g_rps.size();
        images = g_images; buffers = g_buffers;
    }
    g_log("probe frame %u: %zu passes, %u compute dispatches outside passes, %zu depth pipelines (%zu dynamic-depth), %zu render passes, %zu views, scene depth %p",
          f, current.size(), outside, depthPipes, dynPipes, rps, views, (void*)g_sceneImg);
    g_log("  in-frame: camera taken at pass %d, interface pass armed %d (markers ahead of its draw %d)",
          diagScene, diagIface, diagIfaceDraw);
    // compare ops as Vulkan numbers them: 0 never, 1 less, 2 equal, 3 less or equal, 4 greater, 5 not equal, 6 greater or equal, 7 always
    for (size_t i = 0; i < current.size(); ++i)
    {
        char sizes[96] = {};
        for (unsigned k = 0; k < current[i].firstCount; ++k) { char one[16]; std::snprintf(one, sizeof(one), "%s%u", k ? "," : "", current[i].first[k]); Cat(sizes, sizeof(sizes), one); }
        g_log("  pass %2zu: %s draws %u indirect %u dispatch %u skipped %u | depth test %u write %u off %u ops 0x%02x | depth image %p | first draws %s", i, current[i].desc, current[i].draws,
              current[i].indirect, current[i].dispatch, current[i].skipped, current[i].depthTest, current[i].depthWrite, current[i].depthOff, current[i].depthOps, (void*)current[i].depthImg, sizes);
    }
    {
        std::lock_guard<std::mutex> lk2(g_recMu);
        if (!g_rec.empty()) {
            g_log("  scene depth pass %s, %zu draws in order (verts@material, w = writes depth):", g_recDesc.c_str(), g_rec.size());
            std::vector<VkShaderModule> mats;
            char line[380] = {}; unsigned inLine = 0;
            for (const DrawRec& r : g_rec) {
                size_t k = 0; for (; k < mats.size(); ++k) if (mats[k] == r.frag) break;
                if (k == mats.size()) mats.push_back(r.frag);
                char one[32]; std::snprintf(one, sizeof(one), "%s%u@%c%zu", inLine ? " " : "", r.verts, (r.depth & 2) ? 'w' : '-', k);
                Cat(line, sizeof(line), one);
                if (++inLine == 24) { g_log("    %s", line); line[0] = 0; inLine = 0; }
            }
            if (inLine) g_log("    %s", line);
            for (size_t k = 0; k < mats.size(); ++k) g_log("    material %zu = fragment shader %p", k, (void*)mats[k]);
            g_rec.clear();
        }
    }
    g_log("  images created so far %u (distinct format/usage/size %zu):", g_imageTotal.load(), images.size());
    for (const auto& s : images) {
        char fb[48] = {}; AppendFmt(fb, sizeof(fb), (VkFormat)s.key[0]);
        g_log("    %5u x %s usage 0x%x %ux%u", s.count, fb, s.key[1], s.key[2], s.key[3]);
    }
    g_log("  buffers created so far %u (distinct usage/size class %zu)", g_bufferTotal.load(), buffers.size());
}

}  // namespace rtx::vkprobe
