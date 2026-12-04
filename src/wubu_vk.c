/*
 * wubu_vk.c -- the Vulkan half of WuBuCapture: decode, scale, present.
 *
 * Replaces the D3D11 device, both shader passes, the swap chain and the present
 * call. Media Foundation still owns capture (there is no Vulkan capture API on
 * Windows); everything after "here is a YUY2 frame" is now Vulkan.
 *
 * ARCHITECTURE (deliberately the same shape as the fixed D3D11 path)
 *   staging buffer  --copy-->  packed YUY2 image (960x1080 R8G8B8A8_UNORM)
 *   compute decode            -> 1920x1080 RGBA8, limited-range BT.709
 *   graphics blit             -> swapchain image, one linear tap per pixel
 *   vkQueuePresentKHR         -> VK_PRESENT_MODE_IMMEDIATE_KHR (tear: no vsync wait)
 *
 * WHY IMMEDIATE: the D3D11 path's 1.5 ms arrival->Present came from
 * DXGI_PRESENT_ALLOW_TEARING; the Vulkan spec's equivalent is IMMEDIATE ("does
 * not wait for vertical blanking, may result in tearing, no queueing"). FIFO is
 * the measured-slow option and is only used if the driver refuses IMMEDIATE.
 *
 * The decode maths is a line-for-line port of the fixed D3D11 shader. If the two
 * ever disagree the picture changes silently, so they must be changed together.
 */
#define COBJMACROS 1
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>

#include "wubu_vk.h"
#include "wubu_osd.h"
#include <math.h>
#include "gen/decode_spv.h"
#include "gen/blit_vert_spv.h"
#include "gen/blit_frag_spv.h"
#include "gen/blockdiff_spv.h"
#include "gen/tv_spv.h"
#include "gen/mcfi_spv.h"
#include "wubu_cadence.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vulkan/vulkan.h>

#define MAX_FRAMES_IN_FLIGHT 2
/*
 * Frame generation presents MORE THAN ONE image per wubu_vk_frame() call (typically
 * 2 of every 3 calls at 60 -> 100 Hz), and each present needs its own acquire and
 * render semaphore. Reusing one pair across slots means slot 2 signals a semaphore
 * whose wait from slot 1 has not been consumed yet -- undefined per the Vulkan spec,
 * and drivers resolve it by dropping the wait, so the swapchain image is presented
 * before its rendering has landed. That is the black flash: it hit every frame whose
 * slot count was 2, which is ~39% of frames, always, not just in fullscreen.
 */
#define WUBU_MAX_SLOTS 8

struct wubu_vk {
    VkInstance        instance;
    VkSurfaceKHR      surface;
    VkPhysicalDevice  phys;
    VkDevice          dev;
    VkQueue           queue;
    uint32_t          qfam;
    VkSwapchainKHR    swap;
    VkFormat          format;
    VkColorSpaceKHR   colorspace;
    VkExtent2D        extent;
    VkPresentModeKHR  presentMode;

    uint32_t          nImages;
    VkImage          *images;
    VkImageView      *views;
    VkFramebuffer    *fbufs;

    VkRenderPass      rp;
    VkPipelineLayout  gfxLayout;
    VkPipeline        gfxPipe;

    VkDescriptorSetLayout setLayoutC;   /* compute: packed sampler + storage */
    VkDescriptorSetLayout setLayoutG;   /* graphics: rgba sampler            */
    VkDescriptorPool  descPool;
    VkDescriptorSet   descC, descG;

    VkSampler         sampNear;
    VkSampler         sampLinear;
    VkPipelineLayout  compLayout;
    VkPipeline        compPipe;

    VkImage           yuy2Img;   VkDeviceMemory yuy2Mem;   VkImageView yuy2View;
    VkImage           rgbaImg;   VkDeviceMemory rgbaMem;   VkImageView rgbaView;

    VkBuffer          staging;    VkDeviceMemory stagingMem;  void *stagingPtr;
    VkDeviceSize      srcBytes;

    VkCommandPool     cmdPool;
    VkCommandBuffer   cmd[MAX_FRAMES_IN_FLIGHT];

    VkSemaphore       semAcquire[MAX_FRAMES_IN_FLIGHT];
    VkSemaphore       semRender[MAX_FRAMES_IN_FLIGHT];
    VkSemaphore       semAcq2[MAX_FRAMES_IN_FLIGHT][WUBU_MAX_SLOTS];   /* one pair per presented slot */
    VkSemaphore       semRen2[MAX_FRAMES_IN_FLIGHT][WUBU_MAX_SLOTS];
    VkFence           fence[MAX_FRAMES_IN_FLIGHT];
    uint32_t          frame;
    uint32_t          lastImage;

    /* duplicate-frame detection: feeds wubu_cadence so the REAL content rate is
       known before anything tries to generate frames (a console saying 60 fps while
       drawing 30 sends A A B B). */
    VkImage        prevImg;  VkDeviceMemory prevMem;  VkImageView prevView;
    VkBuffer       statsBuf; VkDeviceMemory statsMem;         /* 16 B, SSBO + transfer src */
    VkBuffer       statsStg[MAX_FRAMES_IN_FLIGHT];
    VkDeviceMemory statsStgMem[MAX_FRAMES_IN_FLIGHT];
    void          *statsStgPtr[MAX_FRAMES_IN_FLIGHT];
    VkDescriptorSetLayout setLayoutD;
    VkDescriptorSet    descD;
    VkPipelineLayout   diffLayout;
    VkPipeline         diffPipe;
    /* F1 TV-demo chain: interpolated/sharpen/colour output image plus the two
       frames the interpolation needs (last real frame, and a held new frame). */
    VkImage        demoImg;     VkDeviceMemory demoMem;     VkImageView demoView;
    VkImage        prevRealImg; VkDeviceMemory prevRealMem; VkImageView prevRealView;
    VkImage        pendingImg;  VkDeviceMemory pendingMem;  VkImageView pendingView;
    int            prevRealValid, pendingValid;
    VkDescriptorSetLayout setLayoutT;
    VkDescriptorSet    descT1, descT2, descG2, descM;
    VkPipelineLayout   tvLayout;
    VkPipeline         tvPipe;
    VkPipeline         mcfiPipe;       /* block-matching interpolation into pending */
    VkImageLayout      pendLayout, demoLayout;
    int                mcfiOff;        /* WUBU_MCFI=0: A/B the interpolator off */     /* pending's current layout; a wrong oldLayout stalls the driver */
    int                demoOn;
    float              tvSharpen, tvSat;
    int                demoBlend, demoUsePending;
    /* FIXED-RATIO FRAME GENERATION (100 Hz panel, 60 Hz source = 5:3).
       With a faster panel, holding each 60 fps frame for 1.667 refreshes is the
       judder: the picture is held 2,2,1 refreshes. Generating the missing output
       frames makes every refresh carry its own frame, and a FIFO swapchain then
       lands each present on a scan boundary, which is what removes the tearing. */
    unsigned long long presents;   /* output frames actually presented */
    int                genOn;
    double             outHz;          /* panel refresh, 0 = derive from presents */
    double             genAcc;         /* fractional output frames owed so far */
    double             genLastT;
    double             genSrcMs;       /* MEASURED source frame interval, not a guess */
    double             genLastSrc;     /* last capture arrival stamp (ms) */
    double             genPhase;       /* legacy ramp; the clock now decides the phase */
    double             genPrevArr;     /* capture arrival of prevReal (ms, QPC) */
    double             motionGate;     /* maxBlockDiff above which blending would smear */
    double             genNextT;       /* deadline for the next generated present (s) */
    int                osdInit;
    double             osdUntil;       /* OSD display deadline (s), 0 = none */
    VkImage            osdImg;         /* CPU-written RGBA the compute pass composites */
    VkDeviceMemory     osdMem;
    VkBuffer           osdStg;
    VkDeviceMemory     osdStgMem;
    VkImageLayout      osdLayout;
    VkImageView        osdView;
    void              *osdPtr;
    uint32_t           osdW, osdH;
    char               osdL1[48], osdL2[64];
    int                osdAccent;
    double             lastPresT, paceSum, paceSum2, paceMax;
    unsigned long long paceN, paceOn;
    unsigned long long presAll, presBlend;   /* how often an interpolated frame was shown */
    VkBuffer       capBuf[MAX_FRAMES_IN_FLIGHT];      /* 16x16 RGB of the presented image */
    VkDeviceMemory capMem[MAX_FRAMES_IN_FLIGHT];
    void          *capPtr[MAX_FRAMES_IN_FLIGHT];
    unsigned long long capN, capBlack;                /* presented-images sampled / black */
    double aLast;                                     /* previous presented phase */
    double aStepSum, aStepSum2; int aStepN;           /* uniformity of phase advance */
    double             panelMs;       /* TRUE panel period: 16.6845, not 16.6667 */
    double             nextTick;      /* presentation grid, ms on the QPC clock */
    double             lastPres, credit;   /* token bucket for even drops */
    int                forcePresent;  /* -1 auto, 0 immediate, 1 mailbox, 2 fifo */
    unsigned long long dropSurplus, presentedGate;
    int                srcDup;        /* this frame repeats the previous picture */
    unsigned long long dupHeld;       /* repeats held instead of presented */
    int                genCap;         /* max presents per source frame for this ratio */
    VkPresentModeKHR   wantMode;
    VkCommandBuffer    cmdGen[MAX_FRAMES_IN_FLIGHT];

    struct wubu_cadence *cad;
    wubu_vk_content     content;
    int                frameNo;

    int               srcW, srcH;
    int               fitMode;
    char              note[192];
    char              errmsg[256];
};

/* seconds from the performance counter; the gen accumulator is timed against it */
static double qpc_dbl(void) {
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart / (double)f.QuadPart;
}

/*
 * ON-SCREEN FEEDBACK, TELEVISION STYLE.
 *
 * History worth keeping: this started as vkCmdClearAttachments("two rectangles"),
 * which is why F1 produced a big black box over the game. A TV says "HDMI 3",
 * "MOVIE", "GAME" with a soft translucent pill and clean lettering -- so the pill
 * and the text are rasterised on the CPU (wubu_osd.c) into an RGBA image, and the
 * TV compute pass composites it with real alpha. No second pipeline, no blend
 * state, no font shader.
 *
 * The image is host-visible, so showing a message is a memcpy; the device is
 * idled first because the GPU may still be sampling the previous message.
 */
static void osd_upload(wubu_vk *c, const char *l1, const char *l2, int accent) {
    if (!c->osdPtr || !c->osdView || !c->osdStg) {
        fprintf(stderr, "osd: UPLOAD SKIPPED ptr=%p view=%p stg=%p  <-- this is why nothing appears\n",
                (void *)c->osdPtr, (void *)c->osdView, (void *)c->osdStg);
        return;
    }
    uint32_t *px = (uint32_t *)c->osdPtr;
    wubu_osd_draw(px, (int)c->osdW, (int)c->osdH, l1, l2, accent);
    /* wubu_osd writes 0xAARRGGBB (B,G,R,A in memory); the image is R8G8B8A8 */
    size_t n = (size_t)c->osdW * c->osdH;
    for (size_t i = 0; i < n; i++) {
        uint32_t v = px[i];
        px[i] = (v & 0xFF00FF00u) | ((v >> 16) & 0xFFu) | ((v & 0xFFu) << 16);
    }
    snprintf(c->osdL1, sizeof c->osdL1, "%s", l1 ? l1 : "");
    snprintf(c->osdL2, sizeof c->osdL2, "%s", l2 ? l2 : "");
    c->osdAccent = accent;

    /*
     * One-shot upload. Only a keystroke gets here, so a device-wide wait is far
     * cheaper than another set of fences -- and it guarantees the previous message
     * is not still being sampled while the staging buffer is rewritten.
     */
    vkDeviceWaitIdle(c->dev);
    VkCommandBufferAllocateInfo ci;
    memset(&ci, 0, sizeof(ci));
    ci.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ci.commandPool = c->cmdPool;
    ci.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ci.commandBufferCount = 1;
    VkCommandBuffer ocb = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(c->dev, &ci, &ocb) != VK_SUCCESS) return;
    VkCommandBufferBeginInfo obi;
    memset(&obi, 0, sizeof(obi));
    obi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    obi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(ocb, &obi);

    VkImageMemoryBarrier ob;
    memset(&ob, 0, sizeof(ob));
    ob.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    ob.oldLayout = c->osdLayout ? c->osdLayout : VK_IMAGE_LAYOUT_UNDEFINED;
    ob.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    ob.srcQueueFamilyIndex = ob.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ob.image = c->osdImg;
    ob.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ob.subresourceRange.levelCount = 1;
    ob.subresourceRange.layerCount = 1;
    ob.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    ob.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(ocb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &ob);

    VkBufferImageCopy bic;
    memset(&bic, 0, sizeof(bic));
    bic.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bic.imageSubresource.layerCount = 1;
    bic.imageExtent.width = c->osdW;
    bic.imageExtent.height = c->osdH;
    bic.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(ocb, c->osdStg, c->osdImg,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);

    ob.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    ob.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    ob.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    ob.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(ocb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &ob);
    vkEndCommandBuffer(ocb);

    VkSubmitInfo osi;
    memset(&osi, 0, sizeof(osi));
    osi.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    osi.commandBufferCount = 1;
    osi.pCommandBuffers = &ocb;
    if (vkQueueSubmit(c->queue, 1, &osi, VK_NULL_HANDLE) == VK_SUCCESS) vkDeviceWaitIdle(c->dev);
    vkFreeCommandBuffers(c->dev, c->cmdPool, 1, &ocb);
    c->osdLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    c->osdInit = 1;   /* upload owns the layout; the in-pass claim must stay inert */
}

/*
 * Where the pill sits, in SOURCE texels (the tv pass works in source space).
 * Returns 0 width when there is nothing to show, which is how the shader knows.
 */
static void osd_rect(wubu_vk *c, float *out) {
    out[0] = out[1] = out[2] = out[3] = 0.0f;
    if (c->osdUntil <= 0.0) return;
    if (qpc_dbl() > c->osdUntil) { c->osdUntil = 0.0; return; }
    float w = (float)c->srcW * 0.34f;
    if (w < 300.0f) w = 300.0f;
    float h = w * (float)c->osdH / (float)c->osdW;
    out[0] = 24.0f;
    out[1] = 24.0f;
    out[2] = w;
    out[3] = h;
}

/* first use: the image was created PREINITIALIZED, so claim it for sampling once */
static void osd_layout_once(wubu_vk *c, VkCommandBuffer cb) {
    if (c->osdInit || !c->osdImg) return;
    VkImageMemoryBarrier b;
    memset(&b, 0, sizeof(b));
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = VK_IMAGE_LAYOUT_PREINITIALIZED;
    b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = c->osdImg;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    c->osdInit = 1;
}

static void seterr(wubu_vk *c, const char *what, int code) {
    if (!c) return;
    snprintf(c->errmsg, sizeof(c->errmsg), "%s (VkResult %d)", what, code);
}

/* ---- small helpers ---- */

static uint32_t find_mem(wubu_vk *c, uint32_t typeBits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(c->phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((typeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

static VkShaderModule mkshader(wubu_vk *c, const uint32_t *code, size_t bytes) {
    VkShaderModuleCreateInfo ci;
    memset(&ci, 0, sizeof(ci));
    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ci.codeSize = bytes;
    ci.pCode = code;
    VkShaderModule m = VK_NULL_HANDLE;
    VkResult r = vkCreateShaderModule(c->dev, &ci, NULL, &m);
    if (r != VK_SUCCESS) seterr(c, "vkCreateShaderModule", r);
    return m;
}


/*
 * FIXED-RATIO FRAME GENERATION.
 *
 * 100 Hz panel, 60 Hz source: the source delivers a frame every 16.68 ms while the
 * panel wants one every 10.00 ms. Presenting each source frame once means it is
 * held for 1.667 refreshes -- the 2,2,1 cadence that reads as judder -- and with
 * IMMEDIATE it also lands mid-scan, which is the tearing. Neither is a bug in the
 * present call; the output simply has fewer frames than the display has slots.
 *
 * So generate the missing ones: for every slot between two REAL frames, show
 * mix(prevReal, cur, alpha) with alpha walking 1/n .. 1.0, and present with FIFO
 * so each frame occupies exactly one refresh and lands on a scan boundary.
 *
 * COST, stated plainly because it is unavoidable: interpolation cannot show a
 * frame before it exists, so the output runs one source interval behind (16.7 ms),
 * plus up to one refresh of FIFO queueing (10 ms). That is the trade every frame
 * generator makes -- FSR3, DLSS3 and LSFG inclusive.
 *
 * The slot count comes from an accumulator over real arrival times, not from a
 * nominal 60/100, so a 59.3 Hz console stream on a 99.982 Hz panel still lands an
 * average of exactly one frame per refresh instead of drifting into beats.
 */
static int grid_wait(wubu_vk *c);   /* presentation grid; defined with the panel setter */

static int frame_gen(wubu_vk *c, const void *yuy2, int pitch, int fitMode, double *outPresentMs,
                     double srcTimeMsMs);

static int make_image(wubu_vk *c, uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags use,
                      VkImage *img, VkDeviceMemory *mem, VkImageView *view, VkImageAspectFlags asp) {
    VkImageCreateInfo ic;
    memset(&ic, 0, sizeof(ic));
    ic.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ic.imageType = VK_IMAGE_TYPE_2D;
    ic.format = fmt;
    ic.extent.width = w; ic.extent.height = h; ic.extent.depth = 1;
    ic.mipLevels = 1; ic.arrayLayers = 1;
    ic.samples = VK_SAMPLE_COUNT_1_BIT;
    ic.tiling = VK_IMAGE_TILING_OPTIMAL;
    ic.usage = use;
    ic.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult r = vkCreateImage(c->dev, &ic, NULL, img);
    if (r != VK_SUCCESS) { seterr(c, "vkCreateImage", r); return 1; }

    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(c->dev, *img, &mr);
    uint32_t mt = find_mem(c, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) { seterr(c, "no DEVICE_LOCAL memory type", 0); return 1; }

    VkMemoryAllocateInfo ma;
    memset(&ma, 0, sizeof(ma));
    ma.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ma.allocationSize = mr.size;
    ma.memoryTypeIndex = mt;
    r = vkAllocateMemory(c->dev, &ma, NULL, mem);
    if (r != VK_SUCCESS) { seterr(c, "vkAllocateMemory(image)", r); return 1; }
    vkBindImageMemory(c->dev, *img, *mem, 0);

    VkImageViewCreateInfo vi;
    memset(&vi, 0, sizeof(vi));
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = *img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange.aspectMask = asp;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.layerCount = 1;
    r = vkCreateImageView(c->dev, &vi, NULL, view);
    if (r != VK_SUCCESS) { seterr(c, "vkCreateImageView", r); return 1; }
    return 0;
}

static int make_swapchain(wubu_vk *c, int w, int h) {
    VkSurfaceCapabilitiesKHR caps;
    VkResult r = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(c->phys, c->surface, &caps);
    if (r != VK_SUCCESS) { seterr(c, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR", r); return 1; }

    /*
     * A MINIMISED window legitimately reports currentExtent 0x0, and that is not
     * UINT32_MAX, so the old test accepted it and created a 0x0 swapchain: the log
     * read "swapchain 1264x681 -> 0x0 (requested 1264x681) rc=0", every present then
     * failed and the app fell back to D3D11 and exited. Minimising is not an error.
     * Treat a zero extent as "use what the window asked for".
     */
    uint32_t ew = caps.currentExtent.width, eh = caps.currentExtent.height;
    if (ew == 0 || eh == 0 || ew == UINT32_MAX) { ew = (uint32_t)w; eh = (uint32_t)h; }
    if (caps.minImageExtent.width  && ew < caps.minImageExtent.width)  ew = caps.minImageExtent.width;
    if (caps.minImageExtent.height && eh < caps.minImageExtent.height) eh = caps.minImageExtent.height;
    if (caps.maxImageExtent.width  && ew > caps.maxImageExtent.width)  ew = caps.maxImageExtent.width;
    if (caps.maxImageExtent.height && eh > caps.maxImageExtent.height) eh = caps.maxImageExtent.height;
    if (ew == 0 || eh == 0) { seterr(c, "swapchain extent is 0x0", 0); return 1; }
    c->extent.width = ew; c->extent.height = eh;

    uint32_t n = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(c->phys, c->surface, &n, NULL);
    VkPresentModeKHR *pm = (VkPresentModeKHR *)calloc(n ? n : 1, sizeof(*pm));
    vkGetPhysicalDeviceSurfacePresentModesKHR(c->phys, c->surface, &n, pm);
    if (c->wantMode == VK_PRESENT_MODE_FIFO_KHR) {
        /*
         * Frame generation wants a vblank-locked present, but NOT FIFO's blocking.
         *
         * FIFO makes each present wait for a vblank, and 100/60 = 1.667 means two
         * presents in some source intervals: 2 x 10 ms of waiting per 16.7 ms of
         * budget. Measured that way: 48.5 fps and 28-39 ms latency -- the vsync waits
         * alone ate the frame.
         *
         * MAILBOX presents at the vblank too, so the swap still lands on a scan
         * boundary (no tear), but a present never blocks: if the queue is full the
         * newest image replaces the one waiting. Producing exactly one image per
         * refresh means nothing is ever replaced, so this is tear-free AND free of
         * the stall that FIFO imposes.
         */
        /* Same rule as below: IMMEDIATE, never MAILBOX (rejected on sight). */
        c->presentMode = VK_PRESENT_MODE_FIFO_KHR;
        for (uint32_t i = 0; i < n; i++) if (pm[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) c->presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
    } else {
        /*
         * MAILBOX FIRST, and measured rather than assumed. One present per captured
         * frame at 60 fps into a 100 Hz panel, all three modes tried on the same build:
         *
         *   immediate  lat 1.7 / 2.4 ms   pres 5.24 ms   may tear
         *   mailbox    lat 1.8 / 2.6 ms   pres 2.44 ms   no tear
         *   fifo       lat 8.7 / 27.5 ms  pres 6.79 ms   no tear
         *
         * MAILBOX costs 0.1 ms over immediate and cannot tear, because it does not
         * block while the queue has room -- FIFO's cost is the blocking, not the
         * vblank lock. So: MAILBOX, then immediate, then FIFO as the floor.
         */
        /*
         * IMMEDIATE FIRST -- this is what the first Vulkan-default build did, and the
         * owner judged that build better than the MAILBOX one that replaced it. It is
         * his eyes on the glass, and the measurement agrees that there is nothing to
         * choose between them on latency (1.7/2.9 vs 1.7/2.7 ms); what MAILBOX bought
         * was tear-freedom on paper, which he did not ask to trade responsiveness for.
         * The surplus bucket upstream already keeps unshowable frames off the queue,
         * so most presents land where a scan can use them.
         */
        /*
         * MAILBOX by default: the standing complaint is tearing, and MAILBOX is the only
         * mode that is both tear-free and non-blocking (2.6 ms present against FIFO's
         * blocking 27.5 ms worst case). It cannot tear because the image is collected by
         * a scan, not swapped mid-scan.
         *
         * F2 cycles MAILBOX -> FIFO -> IMMEDIATE live for anyone who would rather have
         * the immediate flip and accept the tear; the title bar shows IMM / MBX / FIFO.
         */
        /*
         * MAILBOX IS OUT. It was the "safe" choice on paper -- cannot tear, never blocks
         * -- but on the glass it holds each image until a scan collects it, which reads
         * as lag, and the owner rejected it on sight. Kept reachable only through
         * WUBU_PRESENT=mailbox for measurement; never chosen automatically, never in the
         * F2 rotation.
         *
         * So: IMMEDIATE (what he judged best, lowest latency) with FIFO as the fallback
         * when a driver does not offer immediate.
         */
        c->presentMode = VK_PRESENT_MODE_FIFO_KHR;
        for (uint32_t i = 0; i < n; i++) if (pm[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) c->presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
    }
    /*
     * A live override from the keyboard (wubu_vk_cycle_present) wins over the automatic
     * choice: on this panel the automatic choice cannot satisfy both "responsive" and
     * "no tearing" at once, so the owner gets to flip between them and judge by eye.
     */
    if (c->forcePresent >= 0) {
        VkPresentModeKHR want = (c->forcePresent == 0) ? VK_PRESENT_MODE_IMMEDIATE_KHR
                             : (c->forcePresent == 1) ? VK_PRESENT_MODE_MAILBOX_KHR
                                                      : VK_PRESENT_MODE_FIFO_KHR;
        for (uint32_t i = 0; i < n; i++) if (pm[i] == want) c->presentMode = want;
    }
    /*
     * WUBU_PRESENT=immediate|mailbox|fifo -- measure the three without a rebuild.
     *
     * At 60 fps of content on a 100 Hz panel these are the only three honest choices,
     * and they trade exactly what they look like they trade:
     *   immediate  ~2 ms latency, may tear (flip can land mid-scan)
     *   mailbox    vblank-locked so no tear, never blocks, queue holds the newest
     *   fifo       vblank-locked, blocks, adds a full refresh of latency
     * 60/100 = 1.667 means the picture cannot advance evenly on ANY of them without
     * synthesised frames; what the mode changes is latency and tearing.
     */
    {
        const char *pmv = getenv("WUBU_PRESENT");
        if (pmv && *pmv) {
            VkPresentModeKHR want2 = c->presentMode;
            if (!_stricmp(pmv, "immediate")) want2 = VK_PRESENT_MODE_IMMEDIATE_KHR;
            else if (!_stricmp(pmv, "mailbox")) want2 = VK_PRESENT_MODE_MAILBOX_KHR;
            else if (!_stricmp(pmv, "fifo"))    want2 = VK_PRESENT_MODE_FIFO_KHR;
            int avail = 0;
            for (uint32_t i = 0; i < n; i++) if (pm[i] == want2) avail = 1;
            if (avail) c->presentMode = want2;
            else fprintf(stderr, "vk: WUBU_PRESENT=%s not offered by this surface\n", pmv);
        }
    }
    free(pm);

    uint32_t want = caps.minImageCount + 1;
    if (caps.maxImageCount && want > caps.maxImageCount) want = caps.maxImageCount;

    VkSwapchainCreateInfoKHR sc;
    memset(&sc, 0, sizeof(sc));
    sc.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sc.surface = c->surface;
    sc.minImageCount = want;
    sc.imageFormat = c->format;
    sc.imageColorSpace = c->colorspace;
    sc.imageExtent = c->extent;
    sc.imageArrayLayers = 1;
    /* TRANSFER_SRC so the presenter can sample what it actually hands to the
       compositor: the black-flash counter reads this back. */
    sc.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    sc.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sc.preTransform = caps.currentTransform;
    sc.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sc.presentMode = c->presentMode;
    sc.clipped = VK_TRUE;
    sc.oldSwapchain = c->swap;

    r = vkCreateSwapchainKHR(c->dev, &sc, NULL, &c->swap);
    if (r != VK_SUCCESS) { seterr(c, "vkCreateSwapchainKHR", r); return 1; }
    if (sc.oldSwapchain) vkDestroySwapchainKHR(c->dev, sc.oldSwapchain, NULL);

    vkGetSwapchainImagesKHR(c->dev, c->swap, &c->nImages, NULL);
    c->images = (VkImage *)calloc(c->nImages, sizeof(VkImage));
    c->views  = (VkImageView *)calloc(c->nImages, sizeof(VkImageView));
    c->fbufs  = (VkFramebuffer *)calloc(c->nImages, sizeof(VkFramebuffer));
    vkGetSwapchainImagesKHR(c->dev, c->swap, &c->nImages, c->images);

    for (uint32_t i = 0; i < c->nImages; i++) {
        VkImageViewCreateInfo vi;
        memset(&vi, 0, sizeof(vi));
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = c->images[i];
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = c->format;
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vi.subresourceRange.levelCount = 1;
        vi.subresourceRange.layerCount = 1;
        r = vkCreateImageView(c->dev, &vi, NULL, &c->views[i]);
        if (r != VK_SUCCESS) { seterr(c, "vkCreateImageView(swap)", r); return 1; }

        VkFramebufferCreateInfo fi;
        memset(&fi, 0, sizeof(fi));
        fi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fi.renderPass = c->rp;
        fi.attachmentCount = 1;
        fi.pAttachments = &c->views[i];
        fi.width = c->extent.width;
        fi.height = c->extent.height;
        fi.layers = 1;
        r = vkCreateFramebuffer(c->dev, &fi, NULL, &c->fbufs[i]);
        if (r != VK_SUCCESS) { seterr(c, "vkCreateFramebuffer", r); return 1; }
    }
    return 0;
}

static void destroy_swapchain(wubu_vk *c) {
    if (!c->dev) return;
    for (uint32_t i = 0; i < c->nImages; i++) {
        if (c->fbufs && c->fbufs[i]) vkDestroyFramebuffer(c->dev, c->fbufs[i], NULL);
        if (c->views && c->views[i]) vkDestroyImageView(c->dev, c->views[i], NULL);
    }
    free(c->fbufs); free(c->views); free(c->images);
    c->fbufs = NULL; c->views = NULL; c->images = NULL; c->nImages = 0;
    if (c->swap) { vkDestroySwapchainKHR(c->dev, c->swap, NULL); c->swap = VK_NULL_HANDLE; }
}

/* ---- create ---- */

const char *wubu_vk_present_short(const wubu_vk *c) {
    if (!c) return "-";
    switch (c->presentMode) {
        case VK_PRESENT_MODE_IMMEDIATE_KHR: return "IMM";
        case VK_PRESENT_MODE_MAILBOX_KHR:   return "MBX";
        case VK_PRESENT_MODE_FIFO_KHR:      return "FIFO";
        default:                            return "?";
    }
}
const char *wubu_vk_present_name(const wubu_vk *c) {
    if (!c) return "?";
    switch (c->presentMode) {
        case VK_PRESENT_MODE_IMMEDIATE_KHR: return "IMMEDIATE (lowest latency, may tear)";
        case VK_PRESENT_MODE_MAILBOX_KHR:   return "MAILBOX (tear-free, never blocks)";
        case VK_PRESENT_MODE_FIFO_KHR:      return "FIFO (tear-free, +1 refresh latency)";
        default:                            return "other";
    }
}

/*
 * Live present-mode cycle. Tearing and immediacy are the same coin: IMMEDIATE lets a
 * flip land mid-scan (tear), MAILBOX cannot tear but the image waits for a scan to pick
 * it up, FIFO adds a full refresh. Nothing in software removes that trade on a 59.936 Hz
 * panel, so make it a key press and an on-screen label instead of an argument.
 */
void wubu_vk_cycle_present(wubu_vk *c) {
    if (!c || !c->dev) return;
    /* MAILBOX is excluded: rejected on sight, so the rotation is IMM <-> FIFO only. */
    if (c->forcePresent < 0 || c->forcePresent == 1) c->forcePresent = 0;   /* -> IMMEDIATE */
    else c->forcePresent = (c->forcePresent == 0) ? 2 : 0;                  /* IMM -> FIFO -> IMM */
    vkDeviceWaitIdle(c->dev);
    uint32_t w = c->extent.width ? c->extent.width : (uint32_t)c->srcW;
    uint32_t h = c->extent.height ? c->extent.height : (uint32_t)c->srcH;
    destroy_swapchain(c);
    int rc = make_swapchain(c, (int)w, (int)h);
    fprintf(stderr, "present: %s (rebuild rc=%d)\n", wubu_vk_present_name(c), rc);

    /* Announce it in the picture, exactly like F1 does. */
    if (c->presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR)
        wubu_vk_osd_text(c, "WUBU  PRESENT  IMMEDIATE", "LOWEST LAG  -  MAY TEAR", 0xFFB400, 2.6);
    else if (c->presentMode == VK_PRESENT_MODE_FIFO_KHR)
        wubu_vk_osd_text(c, "WUBU  PRESENT  FIFO", "TEAR-FREE  -  +1 REFRESH", 0x2E7CFF, 2.6);
    else
        wubu_vk_osd_text(c, "WUBU  PRESENT  MAILBOX", "TEAR-FREE  -  WAITS FOR SCAN", 0x2E7CFF, 2.6);
}

wubu_vk *wubu_vk_create(void *hwnd, int srcW, int srcH, int fitMode, char *err, int errlen) {
    wubu_vk *c = (wubu_vk *)calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->srcW = srcW; c->srcH = srcH; c->fitMode = fitMode;
    c->forcePresent = -1;   /* automatic until the owner presses the key */
    c->srcBytes = (VkDeviceSize)srcW * srcH * 2;
    /*
     * Frame generation has to be chosen BEFORE the swapchain exists.
     *
     * The present mode is baked into a swapchain, and on this box a second
     * swapchain for the same HWND is refused with VK_ERROR_NATIVE_WINDOW_IN_USE_KHR
     * even after vkDeviceWaitIdle + vkDestroySwapchainKHR -- the window is still
     * owned by the DXGI swapchain the capture path keeps. So: read the intent from
     * the environment here, and never rebuild.
     */
    {
        const char *gz = getenv("WUBU_GEN_HZ");
        if (gz) {
            double hz = atof(gz);
            if (hz > 1.0) {
                c->genOn = 1;
                c->outHz = hz;
                /* WUBU_GEN_IMMEDIATE=1 is a probe: it isolates "does FIFO itself get
                   refused by this HWND" from "does frame generation work at all". */
                c->wantMode = getenv("WUBU_GEN_IMMEDIATE") ? VK_PRESENT_MODE_IMMEDIATE_KHR
                                                          : VK_PRESENT_MODE_FIFO_KHR;
            }
        }
    }
    VkResult r;

    VkApplicationInfo ai;
    memset(&ai, 0, sizeof(ai));
    ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    ai.pApplicationName = "WuBuCapture";
    ai.apiVersion = VK_API_VERSION_1_1;

    const char *iext[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME };
    VkInstanceCreateInfo ici;
    memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &ai;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = iext;
    r = vkCreateInstance(&ici, NULL, &c->instance);
    if (r != VK_SUCCESS) { seterr(c, "vkCreateInstance", r); goto fail; }

    VkWin32SurfaceCreateInfoKHR sci;
    memset(&sci, 0, sizeof(sci));
    sci.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
    sci.hwnd = (HWND)hwnd;
    sci.hinstance = GetModuleHandleA(NULL);
    r = vkCreateWin32SurfaceKHR(c->instance, &sci, NULL, &c->surface);
    if (r != VK_SUCCESS) { seterr(c, "vkCreateWin32SurfaceKHR", r); goto fail; }

    uint32_t nd = 0;
    vkEnumeratePhysicalDevices(c->instance, &nd, NULL);
    if (!nd) { seterr(c, "no Vulkan physical devices", 0); goto fail; }
    VkPhysicalDevice *pd = (VkPhysicalDevice *)calloc(nd, sizeof(*pd));
    vkEnumeratePhysicalDevices(c->instance, &nd, pd);

    int picked = 0;
    for (uint32_t i = 0; i < nd && !picked; i++) {
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(pd[i], &qn, NULL);
        VkQueueFamilyProperties *qf = (VkQueueFamilyProperties *)calloc(qn, sizeof(*qf));
        vkGetPhysicalDeviceQueueFamilyProperties(pd[i], &qn, qf);
        for (uint32_t q = 0; q < qn; q++) {
            VkBool32 presentOk = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(pd[i], q, c->surface, &presentOk);
            if ((qf[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qf[q].queueFlags & VK_QUEUE_COMPUTE_BIT) && presentOk) {
                c->phys = pd[i]; c->qfam = q; picked = 1; break;
            }
        }
        free(qf);
    }
    free(pd);
    if (!picked) { seterr(c, "no queue family with graphics+compute+present", 0); goto fail; }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci;
    memset(&qci, 0, sizeof(qci));
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = c->qfam;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    const char *dext[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo dci;
    memset(&dci, 0, sizeof(dci));
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = dext;
    r = vkCreateDevice(c->phys, &dci, NULL, &c->dev);
    if (r != VK_SUCCESS) { seterr(c, "vkCreateDevice", r); goto fail; }
    vkGetDeviceQueue(c->dev, c->qfam, 0, &c->queue);

    /* surface format: prefer 8-bit BGRA/RGBA UNORM (no sRGB: the decode already
       outputs display-referred values, applying sRGB twice would crush the picture) */
    {
        uint32_t n = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(c->phys, c->surface, &n, NULL);
        VkSurfaceFormatKHR *sf = (VkSurfaceFormatKHR *)calloc(n ? n : 1, sizeof(*sf));
        vkGetPhysicalDeviceSurfaceFormatsKHR(c->phys, c->surface, &n, sf);
        c->format = sf[0].format; c->colorspace = sf[0].colorSpace;
        for (uint32_t i = 0; i < n; i++) {
            if (sf[i].format == VK_FORMAT_B8G8R8A8_UNORM || sf[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
                c->format = sf[i].format; c->colorspace = sf[i].colorSpace; break;
            }
        }
        free(sf);
    }

    /* render pass: clear (letterbox bars), draw, hand straight to the presenter */
    {
        VkAttachmentDescription at;
        memset(&at, 0, sizeof(at));
        at.format = c->format;
        at.samples = VK_SAMPLE_COUNT_1_BIT;
        at.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        at.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        at.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        at.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        at.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        at.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

        VkAttachmentReference ar;
        memset(&ar, 0, sizeof(ar));
        ar.attachment = 0;
        ar.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkSubpassDescription sp;
        memset(&sp, 0, sizeof(sp));
        sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sp.colorAttachmentCount = 1;
        sp.pColorAttachments = &ar;

        VkSubpassDependency dep;
        memset(&dep, 0, sizeof(dep));
        dep.srcSubpass = VK_SUBPASS_EXTERNAL;
        dep.dstSubpass = 0;
        dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dep.srcAccessMask = 0;
        dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

        VkRenderPassCreateInfo rpi;
        memset(&rpi, 0, sizeof(rpi));
        rpi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        rpi.attachmentCount = 1;
        rpi.pAttachments = &at;
        rpi.subpassCount = 1;
        rpi.pSubpasses = &sp;
        rpi.dependencyCount = 1;
        rpi.pDependencies = &dep;
        r = vkCreateRenderPass(c->dev, &rpi, NULL, &c->rp);
        if (r != VK_SUCCESS) { seterr(c, "vkCreateRenderPass", r); goto fail; }
    }

    fprintf(stderr, "vk:pre-swapchain\n");
    if (make_swapchain(c, srcW, srcH)) { fprintf(stderr, "vk: swapchain create failed: %s\n", c->errmsg); goto fail; }
    fprintf(stderr, "vk:post-swapchain %ux%u %u img mode=%d\n", c->extent.width, c->extent.height, c->nImages, (int)c->presentMode);

    fprintf(stderr, "vk:pre-samplers\n");
    /* samplers */
    {
        VkSamplerCreateInfo si;
        memset(&si, 0, sizeof(si));
        si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        si.magFilter = VK_FILTER_NEAREST; si.minFilter = VK_FILTER_NEAREST;
        si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        r = vkCreateSampler(c->dev, &si, NULL, &c->sampNear);
        if (r != VK_SUCCESS) { seterr(c, "vkCreateSampler(nearest)", r); goto fail; }
        si.magFilter = VK_FILTER_LINEAR; si.minFilter = VK_FILTER_LINEAR;
        si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        r = vkCreateSampler(c->dev, &si, NULL, &c->sampLinear);
        if (r != VK_SUCCESS) { seterr(c, "vkCreateSampler(linear)", r); goto fail; }
    }

    fprintf(stderr, "vk:pre-images\n");
    /* source-sized images: packed YUY2 and decoded RGBA */
    if (make_image(c, (uint32_t)(srcW / 2), (uint32_t)srcH, VK_FORMAT_R8G8B8A8_UNORM,
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                   &c->yuy2Img, &c->yuy2Mem, &c->yuy2View, VK_IMAGE_ASPECT_COLOR_BIT)) goto fail;
    if (make_image(c, (uint32_t)srcW, (uint32_t)srcH, VK_FORMAT_R8G8B8A8_UNORM,
                   VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                   &c->rgbaImg, &c->rgbaMem, &c->rgbaView, VK_IMAGE_ASPECT_COLOR_BIT)) goto fail;
    /* previous decoded frame, to diff against (sampled + copy destination) */
    if (make_image(c, (uint32_t)srcW, (uint32_t)srcH, VK_FORMAT_R8G8B8A8_UNORM,
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                   &c->prevImg, &c->prevMem, &c->prevView, VK_IMAGE_ASPECT_COLOR_BIT)) goto fail;
    /* demo chain output (compute writes, blit reads) */
    if (make_image(c, (uint32_t)srcW, (uint32_t)srcH, VK_FORMAT_R8G8B8A8_UNORM,
                   VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                   &c->demoImg, &c->demoMem, &c->demoView, VK_IMAGE_ASPECT_COLOR_BIT)) goto fail;
    /* the last real frame, and the new frame held for its duplicate tick */
    if (make_image(c, (uint32_t)srcW, (uint32_t)srcH, VK_FORMAT_R8G8B8A8_UNORM,
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                   &c->prevRealImg, &c->prevRealMem, &c->prevRealView, VK_IMAGE_ASPECT_COLOR_BIT)) goto fail;
    /*
     * pending is the INTERPOLATOR'S OUTPUT (mcfi.comp does imageStore into it), so
     * it needs STORAGE. It was created TRANSFER_DST | SAMPLED only, which made every
     * imageStore a write to an image that cannot be a storage target: the write is
     * discarded, pending stays black, the tv pass passes black through, and the
     * compositor gets a black image -- one per interpolated slot, i.e. ~39% of all
     * presents. Measured with the black-present probe: "slot 1/2 img 0 max 0".
     */
    if (make_image(c, (uint32_t)srcW, (uint32_t)srcH, VK_FORMAT_R8G8B8A8_UNORM,
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                   VK_IMAGE_USAGE_STORAGE_BIT,
                   &c->pendingImg, &c->pendingMem, &c->pendingView, VK_IMAGE_ASPECT_COLOR_BIT)) goto fail;

    fprintf(stderr, "vk:pre-staging\n");
    /* staging ring: one tight YUY2 frame, host visible + coherent */
    {
        VkBufferCreateInfo bi;
        memset(&bi, 0, sizeof(bi));
        bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size = c->srcBytes;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        r = vkCreateBuffer(c->dev, &bi, NULL, &c->staging);
        if (r != VK_SUCCESS) { seterr(c, "vkCreateBuffer(staging)", r); goto fail; }
        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(c->dev, c->staging, &mr);
        uint32_t mt = find_mem(c, mr.memoryTypeBits,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mt == UINT32_MAX) { seterr(c, "no host coherent memory for staging", 0); goto fail; }
        VkMemoryAllocateInfo ma;
        memset(&ma, 0, sizeof(ma));
        ma.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ma.allocationSize = mr.size;
        ma.memoryTypeIndex = mt;
        r = vkAllocateMemory(c->dev, &ma, NULL, &c->stagingMem);
        if (r != VK_SUCCESS) { seterr(c, "vkAllocateMemory(staging)", r); goto fail; }
        vkBindBufferMemory(c->dev, c->staging, c->stagingMem, 0);
        r = vkMapMemory(c->dev, c->stagingMem, 0, VK_WHOLE_SIZE, 0, &c->stagingPtr);
        if (r != VK_SUCCESS) { seterr(c, "vkMapMemory(staging)", r); goto fail; }
    }

    /*
     * OSD IMAGE. Host-visible RGBA that the TV compute pass composites into its
     * output, so the display needs no second pipeline, no blend state and no font
     * shader -- see wubu_osd.c for why it is rasterised on the CPU.
     */
    {
        c->osdW = 512; c->osdH = 96;
        VkImageCreateInfo ic;
        memset(&ic, 0, sizeof(ic));
        ic.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ic.imageType = VK_IMAGE_TYPE_2D;
        ic.format = VK_FORMAT_R8G8B8A8_UNORM;
        ic.extent.width = c->osdW; ic.extent.height = c->osdH; ic.extent.depth = 1;
        ic.mipLevels = 1; ic.arrayLayers = 1;
        ic.samples = VK_SAMPLE_COUNT_1_BIT;
        /*
         * OPTIMAL, not LINEAR. NVIDIA's Vulkan guidance is blunt -- "Always use
         * VK_IMAGE_TILING_OPTIMAL ... VK_IMAGE_TILING_LINEAR is not optimal" -- and
         * sampling a linear image here measured 16.7 fps with the OSD present. The
         * pixels go through a staging buffer and vkCmdCopyBufferToImage instead, once
         * per message, which is nothing.
         */
        ic.tiling = VK_IMAGE_TILING_OPTIMAL;
        ic.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ic.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        r = vkCreateImage(c->dev, &ic, NULL, &c->osdImg);
        if (r != VK_SUCCESS) { seterr(c, "vkCreateImage(osd)", r); goto fail; }
        VkMemoryRequirements mr;
        vkGetImageMemoryRequirements(c->dev, c->osdImg, &mr);
        uint32_t mt = find_mem(c, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt == UINT32_MAX) mt = find_mem(c, mr.memoryTypeBits, 0);
        if (mt == UINT32_MAX) { seterr(c, "no memory for osd image", 0); goto fail; }
        VkMemoryAllocateInfo ma;
        memset(&ma, 0, sizeof(ma));
        ma.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ma.allocationSize = mr.size; ma.memoryTypeIndex = mt;
        r = vkAllocateMemory(c->dev, &ma, NULL, &c->osdMem);
        if (r != VK_SUCCESS) { seterr(c, "vkAllocateMemory(osd)", r); goto fail; }
        vkBindImageMemory(c->dev, c->osdImg, c->osdMem, 0);

        /* staging buffer: the CPU writes this, a one-shot copy fills the image */
        VkBufferCreateInfo bc;
        memset(&bc, 0, sizeof(bc));
        bc.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bc.size = (VkDeviceSize)c->osdW * c->osdH * 4;
        bc.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bc.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        r = vkCreateBuffer(c->dev, &bc, NULL, &c->osdStg);
        if (r != VK_SUCCESS) { seterr(c, "vkCreateBuffer(osd staging)", r); goto fail; }
        vkGetBufferMemoryRequirements(c->dev, c->osdStg, &mr);
        mt = find_mem(c, mr.memoryTypeBits,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mt == UINT32_MAX) { seterr(c, "no host coherent memory for osd staging", 0); goto fail; }
        ma.allocationSize = mr.size; ma.memoryTypeIndex = mt;
        r = vkAllocateMemory(c->dev, &ma, NULL, &c->osdStgMem);
        if (r != VK_SUCCESS) { seterr(c, "vkAllocateMemory(osd staging)", r); goto fail; }
        vkBindBufferMemory(c->dev, c->osdStg, c->osdStgMem, 0);
        r = vkMapMemory(c->dev, c->osdStgMem, 0, VK_WHOLE_SIZE, 0, &c->osdPtr);
        if (r != VK_SUCCESS) { seterr(c, "vkMapMemory(osd staging)", r); goto fail; }
        memset(c->osdPtr, 0, (size_t)c->osdW * c->osdH * 4);

        VkImageViewCreateInfo vi;
        memset(&vi, 0, sizeof(vi));
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = c->osdImg;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = VK_FORMAT_R8G8B8A8_UNORM;
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vi.subresourceRange.levelCount = 1;
        vi.subresourceRange.layerCount = 1;
        r = vkCreateImageView(c->dev, &vi, NULL, &c->osdView);
        if (r != VK_SUCCESS) { seterr(c, "vkCreateImageView(osd)", r); goto fail; }
    }

    /*
     * BLACK-PRESENT PROBE.
     *
     * 16x16 RGB sampled from the centre of the image we are about to present, copied
     * into host-visible memory in the same command buffer. Reading the swapchain
     * image is the only way to see what the compositor is actually handed: both
     * PrintWindow and gdigrab proved unreliable here (stale surfaces, 2.6 fps on a
     * 4K desktop), and guessing at the cause cost several builds.
     */
    {
        VkBufferCreateInfo bi; memset(&bi, 0, sizeof(bi));
        bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size = 16 * 16 * 4;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        for (int k = 0; k < MAX_FRAMES_IN_FLIGHT; k++) {
            r = vkCreateBuffer(c->dev, &bi, NULL, &c->capBuf[k]);
            if (r != VK_SUCCESS) { seterr(c, "vkCreateBuffer(cap probe)", r); goto fail; }
            VkMemoryRequirements mr2; vkGetBufferMemoryRequirements(c->dev, c->capBuf[k], &mr2);
            uint32_t mt2 = find_mem(c, mr2.memoryTypeBits,
                                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            if (mt2 == UINT32_MAX) { seterr(c, "no host memory for cap probe", 0); goto fail; }
            VkMemoryAllocateInfo ma2; memset(&ma2, 0, sizeof(ma2));
            ma2.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            ma2.allocationSize = mr2.size; ma2.memoryTypeIndex = mt2;
            r = vkAllocateMemory(c->dev, &ma2, NULL, &c->capMem[k]);
            if (r != VK_SUCCESS) { seterr(c, "vkAllocateMemory(cap probe)", r); goto fail; }
            vkBindBufferMemory(c->dev, c->capBuf[k], c->capMem[k], 0);
            r = vkMapMemory(c->dev, c->capMem[k], 0, VK_WHOLE_SIZE, 0, &c->capPtr[k]);
            if (r != VK_SUCCESS) { seterr(c, "vkMapMemory(cap probe)", r); goto fail; }
        }
    }

    /* stats: 16 B, written by the diff compute, copied to host memory once a frame */
    {
        VkBufferCreateInfo bi; memset(&bi, 0, sizeof(bi));
        bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size = 16;
        bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        r = vkCreateBuffer(c->dev, &bi, NULL, &c->statsBuf);
        if (r != VK_SUCCESS) { seterr(c, "vkCreateBuffer(stats)", r); goto fail; }
        VkMemoryRequirements mr; vkGetBufferMemoryRequirements(c->dev, c->statsBuf, &mr);
        uint32_t mt = find_mem(c, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt == UINT32_MAX) { seterr(c, "no device local memory for stats", 0); goto fail; }
        VkMemoryAllocateInfo ma; memset(&ma, 0, sizeof(ma));
        ma.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ma.allocationSize = mr.size; ma.memoryTypeIndex = mt;
        r = vkAllocateMemory(c->dev, &ma, NULL, &c->statsMem);
        if (r != VK_SUCCESS) { seterr(c, "vkAllocateMemory(stats)", r); goto fail; }
        vkBindBufferMemory(c->dev, c->statsBuf, c->statsMem, 0);

        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        for (int k = 0; k < MAX_FRAMES_IN_FLIGHT; k++) {
            r = vkCreateBuffer(c->dev, &bi, NULL, &c->statsStg[k]);
            if (r != VK_SUCCESS) { seterr(c, "vkCreateBuffer(stats staging)", r); goto fail; }
            vkGetBufferMemoryRequirements(c->dev, c->statsStg[k], &mr);
            mt = find_mem(c, mr.memoryTypeBits,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            if (mt == UINT32_MAX) { seterr(c, "no host coherent memory for stats", 0); goto fail; }
            ma.allocationSize = mr.size; ma.memoryTypeIndex = mt;
            r = vkAllocateMemory(c->dev, &ma, NULL, &c->statsStgMem[k]);
            if (r != VK_SUCCESS) { seterr(c, "vkAllocateMemory(stats staging)", r); goto fail; }
            vkBindBufferMemory(c->dev, c->statsStg[k], c->statsStgMem[k], 0);
            r = vkMapMemory(c->dev, c->statsStgMem[k], 0, VK_WHOLE_SIZE, 0, &c->statsStgPtr[k]);
            if (r != VK_SUCCESS) { seterr(c, "vkMapMemory(stats)", r); goto fail; }
            memset(c->statsStgPtr[k], 0, 16);
        }
    }

    /*
     * NEUTRAL BY DEFAULT. These used to be set to 0.6 / 1.15 here unconditionally,
     * which meant the "store TV" look was permanently on and F1 had nothing left
     * to change -- pressing it looked like a dead key. The demo values live in
     * wubu_vk_set_demo; off = a clean picture (sharpen 0, saturation 1.0).
     */
    c->tvSharpen = 0.0f;
    c->tvSat     = 1.0f;
    /*
     * maxBlockDiff is in 0..255 (16x16 block mean difference), NOT 0..1 -- a gate of
     * 0.06 was therefore always false and interpolated nothing, which is why the
     * first motion-gated build reported interp 0%. Static UI sits near 1; a moving
     * camera sits in the tens.
     */
    c->motionGate = 6.0;
    c->aLast = -1.0;
    {
        const char *m = getenv("WUBU_MCFI");
        if (m && *m == '0') c->mcfiOff = 1;
    }
    {
        const char *g = getenv("WUBU_MOTION_GATE");
        if (g && *g) { double v = atof(g); if (v >= 0.0 && v <= 255.0) c->motionGate = v; }
    }
    c->cad = wubu_cad_create(2.0);
    if (!c->cad) { seterr(c, "wubu_cad_create", 0); goto fail; }

    /* descriptor layouts */
    {
        VkDescriptorSetLayoutBinding b[2];
        memset(b, 0, sizeof(b));
        b[0].binding = 0; b[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b[0].descriptorCount = 1; b[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        b[1].binding = 1; b[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        b[1].descriptorCount = 1; b[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        VkDescriptorSetLayoutCreateInfo li;
        memset(&li, 0, sizeof(li));
        li.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        li.bindingCount = 2; li.pBindings = b;
        r = vkCreateDescriptorSetLayout(c->dev, &li, NULL, &c->setLayoutC);
        if (r != VK_SUCCESS) { seterr(c, "vkCreateDescriptorSetLayout(compute)", r); goto fail; }

        b[0].binding = 0; b[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b[0].descriptorCount = 1; b[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        li.bindingCount = 1;
        r = vkCreateDescriptorSetLayout(c->dev, &li, NULL, &c->setLayoutG);
        if (r != VK_SUCCESS) { seterr(c, "vkCreateDescriptorSetLayout(graphics)", r); goto fail; }

        /* duplicate-frame diff: current + previous frame samplers, and the stats SSBO */
        memset(b, 0, sizeof(b));
        b[0].binding = 0; b[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b[0].descriptorCount = 1; b[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        b[1].binding = 1; b[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b[1].descriptorCount = 1; b[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        b[2].binding = 2; b[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        b[2].descriptorCount = 1; b[2].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        li.bindingCount = 3;
        r = vkCreateDescriptorSetLayout(c->dev, &li, NULL, &c->setLayoutD);
        if (r != VK_SUCCESS) { seterr(c, "vkCreateDescriptorSetLayout(diff)", r); goto fail; }

        /* TV demo: two frame samplers and the output storage image */
        memset(b, 0, sizeof(b));
        b[0].binding = 0; b[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b[0].descriptorCount = 1; b[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        b[1].binding = 1; b[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b[1].descriptorCount = 1; b[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        b[2].binding = 2; b[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        b[2].descriptorCount = 1; b[2].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        b[3].binding = 3; b[3].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b[3].descriptorCount = 1; b[3].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        li.bindingCount = 4;
        r = vkCreateDescriptorSetLayout(c->dev, &li, NULL, &c->setLayoutT);
        if (r != VK_SUCCESS) { seterr(c, "vkCreateDescriptorSetLayout(tv)", r); goto fail; }
    }

    fprintf(stderr, "vk:pre-pipelines\n");
    /* pipelines */
    {
        VkShaderModule sDec = mkshader(c, decode_spv, sizeof(decode_spv));
        VkShaderModule sVert = mkshader(c, blit_vert_spv, sizeof(blit_vert_spv));
        VkShaderModule sFrag = mkshader(c, blit_frag_spv, sizeof(blit_frag_spv));
        if (!sDec || !sVert || !sFrag) goto fail;

        VkPipelineLayoutCreateInfo pl;
        memset(&pl, 0, sizeof(pl));
        pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pl.setLayoutCount = 1; pl.pSetLayouts = &c->setLayoutC;
        r = vkCreatePipelineLayout(c->dev, &pl, NULL, &c->compLayout);
        if (r != VK_SUCCESS) { seterr(c, "vkCreatePipelineLayout(compute)", r); goto fail; }

        VkComputePipelineCreateInfo cp;
        memset(&cp, 0, sizeof(cp));
        cp.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cp.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cp.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cp.stage.module = sDec;
        cp.stage.pName = "main";
        cp.layout = c->compLayout;
        r = vkCreateComputePipelines(c->dev, VK_NULL_HANDLE, 1, &cp, NULL, &c->compPipe);
        if (r != VK_SUCCESS) { seterr(c, "vkCreateComputePipelines", r); goto fail; }

        {
            VkShaderModule sDiff = mkshader(c, blockdiff_spv, sizeof(blockdiff_spv));
            if (!sDiff) goto fail;
            VkPipelineLayoutCreateInfo dl; memset(&dl, 0, sizeof(dl));
            dl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            dl.setLayoutCount = 1; dl.pSetLayouts = &c->setLayoutD;
            r = vkCreatePipelineLayout(c->dev, &dl, NULL, &c->diffLayout);
            if (r != VK_SUCCESS) { seterr(c, "vkCreatePipelineLayout(diff)", r); goto fail; }
            VkComputePipelineCreateInfo dp; memset(&dp, 0, sizeof(dp));
            dp.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            dp.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            dp.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            dp.stage.module = sDiff; dp.stage.pName = "main";
            dp.layout = c->diffLayout;
            r = vkCreateComputePipelines(c->dev, VK_NULL_HANDLE, 1, &dp, NULL, &c->diffPipe);
            if (r != VK_SUCCESS) { seterr(c, "vkCreateComputePipelines(diff)", r); goto fail; }
            vkDestroyShaderModule(c->dev, sDiff, NULL);
        }

        {
            VkShaderModule sTv = mkshader(c, tv_spv, sizeof(tv_spv));
            if (!sTv) goto fail;
            VkPushConstantRange pcrT;
            memset(&pcrT, 0, sizeof(pcrT));
            pcrT.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            pcrT.size = 32;   /* params + osd rect */
            VkPipelineLayoutCreateInfo tl; memset(&tl, 0, sizeof(tl));
            tl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            tl.setLayoutCount = 1; tl.pSetLayouts = &c->setLayoutT;
            tl.pushConstantRangeCount = 1; tl.pPushConstantRanges = &pcrT;
            r = vkCreatePipelineLayout(c->dev, &tl, NULL, &c->tvLayout);
            if (r != VK_SUCCESS) { seterr(c, "vkCreatePipelineLayout(tv)", r); goto fail; }
            VkComputePipelineCreateInfo tp; memset(&tp, 0, sizeof(tp));
            tp.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            tp.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            tp.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            tp.stage.module = sTv; tp.stage.pName = "main";
            tp.layout = c->tvLayout;
            r = vkCreateComputePipelines(c->dev, VK_NULL_HANDLE, 1, &tp, NULL, &c->tvPipe);
            if (r != VK_SUCCESS) { seterr(c, "vkCreateComputePipelines(tv)", r); goto fail; }
            vkDestroyShaderModule(c->dev, sTv, NULL);
        }

        /* Motion-compensated interpolator. Same descriptor layout and push-constant
           range as the tv pass, so only the module and the output image differ. */
        {
            VkShaderModule sM = mkshader(c, mcfi_spv, sizeof(mcfi_spv));
            if (sM) {
                VkComputePipelineCreateInfo mp;
                memset(&mp, 0, sizeof(mp));
                mp.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
                mp.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                mp.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                mp.stage.module = sM; mp.stage.pName = "main";
                mp.layout = c->tvLayout;
                r = vkCreateComputePipelines(c->dev, VK_NULL_HANDLE, 1, &mp, NULL, &c->mcfiPipe);
                if (r != VK_SUCCESS) { c->mcfiPipe = VK_NULL_HANDLE;
                    fprintf(stderr, "vk: mcfi pipeline unavailable (%d); blending disabled\n", (int)r); }
                vkDestroyShaderModule(c->dev, sM, NULL);
            }
        }

        VkPushConstantRange pcr;
        memset(&pcr, 0, sizeof(pcr));
        pcr.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        pcr.offset = 0; pcr.size = 16;
        pl.pSetLayouts = &c->setLayoutG;
        pl.pushConstantRangeCount = 1;
        pl.pPushConstantRanges = &pcr;
        r = vkCreatePipelineLayout(c->dev, &pl, NULL, &c->gfxLayout);
        if (r != VK_SUCCESS) { seterr(c, "vkCreatePipelineLayout(graphics)", r); goto fail; }

        VkPipelineShaderStageCreateInfo st[2];
        memset(st, 0, sizeof(st));
        st[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = sVert; st[0].pName = "main";
        st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = sFrag; st[1].pName = "main";

        VkPipelineVertexInputStateCreateInfo vi;
        memset(&vi, 0, sizeof(vi));
        vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

        VkPipelineInputAssemblyStateCreateInfo ia;
        memset(&ia, 0, sizeof(ia));
        ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        VkPipelineViewportStateCreateInfo vs;
        memset(&vs, 0, sizeof(vs));
        vs.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        vs.viewportCount = 1; vs.scissorCount = 1;

        VkPipelineRasterizationStateCreateInfo rs;
        memset(&rs, 0, sizeof(rs));
        rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        rs.lineWidth = 1.0f;

        VkPipelineMultisampleStateCreateInfo ms;
        memset(&ms, 0, sizeof(ms));
        ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

        VkPipelineColorBlendAttachmentState cba;
        memset(&cba, 0, sizeof(cba));
        cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                             VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        VkPipelineColorBlendStateCreateInfo cb;
        memset(&cb, 0, sizeof(cb));
        cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        cb.attachmentCount = 1; cb.pAttachments = &cba;

        VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
        VkPipelineDynamicStateCreateInfo ds;
        memset(&ds, 0, sizeof(ds));
        ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        ds.dynamicStateCount = 2; ds.pDynamicStates = dyn;

        VkGraphicsPipelineCreateInfo gp;
        memset(&gp, 0, sizeof(gp));
        gp.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        gp.stageCount = 2; gp.pStages = st;
        gp.pVertexInputState = &vi;
        gp.pInputAssemblyState = &ia;
        gp.pViewportState = &vs;
        gp.pRasterizationState = &rs;
        gp.pMultisampleState = &ms;
        gp.pColorBlendState = &cb;
        gp.pDynamicState = &ds;
        gp.layout = c->gfxLayout;
        gp.renderPass = c->rp;
        gp.subpass = 0;
        r = vkCreateGraphicsPipelines(c->dev, VK_NULL_HANDLE, 1, &gp, NULL, &c->gfxPipe);
        if (r != VK_SUCCESS) { seterr(c, "vkCreateGraphicsPipelines", r); goto fail; }

        vkDestroyShaderModule(c->dev, sDec, NULL);
        vkDestroyShaderModule(c->dev, sVert, NULL);
        vkDestroyShaderModule(c->dev, sFrag, NULL);
    }

    fprintf(stderr, "vk:pre-descriptors\n");
    /* descriptor pool + sets */
    {
        VkDescriptorPoolSize ps[3];
        memset(ps, 0, sizeof(ps));
        ps[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; ps[0].descriptorCount = 20;
        ps[1].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; ps[1].descriptorCount = 6;
        ps[2].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; ps[2].descriptorCount = 2;
        VkDescriptorPoolCreateInfo pi;
        memset(&pi, 0, sizeof(pi));
        pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        pi.maxSets = 12;
        pi.poolSizeCount = 3;
        pi.pPoolSizes = ps;
        r = vkCreateDescriptorPool(c->dev, &pi, NULL, &c->descPool);
        if (r != VK_SUCCESS) { seterr(c, "vkCreateDescriptorPool", r); goto fail; }

        VkDescriptorSetAllocateInfo ai2;
        memset(&ai2, 0, sizeof(ai2));
        ai2.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ai2.descriptorPool = c->descPool;
        ai2.descriptorSetCount = 1;
        ai2.pSetLayouts = &c->setLayoutC;
        r = vkAllocateDescriptorSets(c->dev, &ai2, &c->descC);
        if (r != VK_SUCCESS) { seterr(c, "vkAllocateDescriptorSets(compute)", r); goto fail; }
        ai2.pSetLayouts = &c->setLayoutG;
        r = vkAllocateDescriptorSets(c->dev, &ai2, &c->descG);
        if (r != VK_SUCCESS) { seterr(c, "vkAllocateDescriptorSets(graphics)", r); goto fail; }

        ai2.pSetLayouts = &c->setLayoutD;
        r = vkAllocateDescriptorSets(c->dev, &ai2, &c->descD);
        if (r != VK_SUCCESS) { seterr(c, "vkAllocateDescriptorSets(diff)", r); goto fail; }

        VkDescriptorImageInfo ii[3];
        memset(ii, 0, sizeof(ii));
        ii[0].sampler = c->sampNear;    ii[0].imageView = c->yuy2View;
        ii[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ii[1].imageView = c->rgbaView;
        ii[1].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ii[2].sampler = c->sampLinear;  ii[2].imageView = c->rgbaView;
        ii[2].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkWriteDescriptorSet w[3];
        memset(w, 0, sizeof(w));
        w[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[0].dstSet = c->descC; w[0].dstBinding = 0; w[0].descriptorCount = 1;
        w[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[0].pImageInfo = &ii[0];
        w[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[1].dstSet = c->descC; w[1].dstBinding = 1; w[1].descriptorCount = 1;
        w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; w[1].pImageInfo = &ii[1];
        w[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[2].dstSet = c->descG; w[2].dstBinding = 0; w[2].descriptorCount = 1;
        w[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[2].pImageInfo = &ii[2];
        vkUpdateDescriptorSets(c->dev, 3, w, 0, NULL);

        VkDescriptorImageInfo di[2];
        memset(di, 0, sizeof(di));
        di[0].sampler = c->sampNear; di[0].imageView = c->rgbaView;
        /* GENERAL, not SHADER_READ_ONLY: the diff pass runs immediately after the
           decode, while rgba is still in GENERAL, and a descriptor declaring a
           different layout than the image is actually in is invalid usage that
           silently reads garbage on some drivers. Sampling from GENERAL is legal. */
        di[0].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        di[1].sampler = c->sampNear; di[1].imageView = c->prevView;
        di[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkDescriptorBufferInfo bi2;
        memset(&bi2, 0, sizeof(bi2));
        bi2.buffer = c->statsBuf; bi2.offset = 0; bi2.range = 16;
        VkWriteDescriptorSet wd[3];
        memset(wd, 0, sizeof(wd));
        for (int k = 0; k < 2; k++) {
            wd[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wd[k].dstSet = c->descD; wd[k].dstBinding = (uint32_t)k; wd[k].descriptorCount = 1;
            wd[k].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            wd[k].pImageInfo = &di[k];
        }
        wd[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wd[2].dstSet = c->descD; wd[2].dstBinding = 2; wd[2].descriptorCount = 1;
        wd[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        wd[2].pBufferInfo = &bi2;
        vkUpdateDescriptorSets(c->dev, 3, wd, 0, NULL);

        /* TV demo sets: (rgba, prevReal) for the blend tick, (pending, pending) for
           the held frame, and a second blit set that reads the demo output. */
        ai2.pSetLayouts = &c->setLayoutT;
        r = vkAllocateDescriptorSets(c->dev, &ai2, &c->descT1);
        if (r != VK_SUCCESS) { seterr(c, "vkAllocateDescriptorSets(tv1)", r); goto fail; }
        r = vkAllocateDescriptorSets(c->dev, &ai2, &c->descT2);
        if (r != VK_SUCCESS) { seterr(c, "vkAllocateDescriptorSets(tv2)", r); goto fail; }

        /* interpolator set: inputs are the two REAL frames, output is pending, which
           the tv pass then reads (descT2) to apply sharpen/colour/OSD on top. */
        if (c->mcfiPipe && c->pendingView) {
            ai2.pSetLayouts = &c->setLayoutT;
            r = vkAllocateDescriptorSets(c->dev, &ai2, &c->descM);
            if (r == VK_SUCCESS) {
                VkDescriptorImageInfo mi[3];
                memset(mi, 0, sizeof(mi));
                mi[0].sampler = c->sampLinear; mi[0].imageView = c->prevRealView;
                mi[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                mi[1].sampler = c->sampLinear; mi[1].imageView = c->rgbaView;
                mi[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                mi[2].imageView = c->pendingView;
                mi[2].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                VkWriteDescriptorSet mw[4];
                memset(mw, 0, sizeof(mw));
                for (int k = 0; k < 3; k++) {
                    mw[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                    mw[k].dstSet = c->descM; mw[k].dstBinding = (uint32_t)k;
                    mw[k].descriptorCount = 1;
                    mw[k].descriptorType = (k < 2) ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                                   : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                    mw[k].pImageInfo = &mi[k];
                }
                VkDescriptorImageInfo moi;
                memset(&moi, 0, sizeof(moi));
                moi.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                moi.imageView = c->osdView;
                moi.sampler = c->sampLinear;
                mw[3].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                mw[3].dstSet = c->descM; mw[3].dstBinding = 3; mw[3].descriptorCount = 1;
                mw[3].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                mw[3].pImageInfo = &moi;
                vkUpdateDescriptorSets(c->dev, 4, mw, 0, NULL);
            } else {
                c->descM = VK_NULL_HANDLE;
            }
        }

        ai2.pSetLayouts = &c->setLayoutG;
        r = vkAllocateDescriptorSets(c->dev, &ai2, &c->descG2);
        if (r != VK_SUCCESS) { seterr(c, "vkAllocateDescriptorSets(blit-demo)", r); goto fail; }

        VkDescriptorImageInfo ti[3];
        memset(ti, 0, sizeof(ti));
        ti[0].sampler = c->sampLinear; ti[0].imageView = c->rgbaView;
        ti[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ti[1].sampler = c->sampLinear; ti[1].imageView = c->prevRealView;
        ti[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ti[2].imageView = c->demoView;
        ti[2].imageLayout = VK_IMAGE_LAYOUT_GENERAL;

        VkWriteDescriptorSet wt[3];
        memset(wt, 0, sizeof(wt));
        for (int k = 0; k < 3; k++) {
            wt[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wt[k].dstSet = c->descT1; wt[k].dstBinding = (uint32_t)k; wt[k].descriptorCount = 1;
            wt[k].descriptorType = (k < 2) ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                           : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            wt[k].pImageInfo = &ti[k];
        }
        vkUpdateDescriptorSets(c->dev, 3, wt, 0, NULL);

        /* second set: pending frame as both inputs */
        ti[0].imageView = c->pendingView;
        ti[1].imageView = c->pendingView;
        for (int k = 0; k < 3; k++) { wt[k].dstSet = c->descT2; wt[k].pImageInfo = &ti[k]; }
        {
            /* OSD sampler on binding 3 for both tv sets */
            VkDescriptorImageInfo oi;
            memset(&oi, 0, sizeof(oi));
            oi.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            oi.imageView = c->osdView;
            oi.sampler = c->sampLinear;
            VkWriteDescriptorSet w3[2];
            memset(w3, 0, sizeof(w3));
            w3[0].sType = w3[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w3[0].dstSet = c->descT1; w3[0].dstBinding = 3;
            w3[1].dstSet = c->descT2; w3[1].dstBinding = 3;
            w3[0].descriptorCount = w3[1].descriptorCount = 1;
            w3[0].descriptorType = w3[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w3[0].pImageInfo = w3[1].pImageInfo = &oi;
            vkUpdateDescriptorSets(c->dev, 2, w3, 0, NULL);
        }
        vkUpdateDescriptorSets(c->dev, 3, wt, 0, NULL);

        VkDescriptorImageInfo gi;
        memset(&gi, 0, sizeof(gi));
        gi.sampler = c->sampLinear;
        gi.imageView = c->demoView;
        gi.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkWriteDescriptorSet wg;
        memset(&wg, 0, sizeof(wg));
        wg.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wg.dstSet = c->descG2; wg.dstBinding = 0; wg.descriptorCount = 1;
        wg.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        wg.pImageInfo = &gi;
        vkUpdateDescriptorSets(c->dev, 1, &wg, 0, NULL);
    }

    fprintf(stderr, "vk:pre-cmdbufs\n");
    /* command pool, buffers, sync */
    {
        VkCommandPoolCreateInfo ci;
        memset(&ci, 0, sizeof(ci));
        ci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        ci.queueFamilyIndex = c->qfam;
        r = vkCreateCommandPool(c->dev, &ci, NULL, &c->cmdPool);
        if (r != VK_SUCCESS) { seterr(c, "vkCreateCommandPool", r); goto fail; }

        VkCommandBufferAllocateInfo cba;
        memset(&cba, 0, sizeof(cba));
        cba.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cba.commandPool = c->cmdPool;
        cba.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cba.commandBufferCount = MAX_FRAMES_IN_FLIGHT;
        r = vkAllocateCommandBuffers(c->dev, &cba, c->cmd);
        if (r == VK_SUCCESS) r = vkAllocateCommandBuffers(c->dev, &cba, c->cmdGen);
        if (r != VK_SUCCESS) { seterr(c, "vkAllocateCommandBuffers", r); goto fail; }

        VkSemaphoreCreateInfo smi;
        memset(&smi, 0, sizeof(smi));
        smi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        VkFenceCreateInfo fci;
        memset(&fci, 0, sizeof(fci));
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        for (int i = 0; i < MAX_FRAMES_IN_FLIGHT; i++) {
            if (vkCreateSemaphore(c->dev, &smi, NULL, &c->semAcquire[i]) != VK_SUCCESS ||
                vkCreateSemaphore(c->dev, &smi, NULL, &c->semRender[i]) != VK_SUCCESS ||
                vkCreateFence(c->dev, &fci, NULL, &c->fence[i]) != VK_SUCCESS) {
                seterr(c, "semaphore/fence create", 0); goto fail;
            }
            for (int k = 0; k < WUBU_MAX_SLOTS; k++) {
                if (vkCreateSemaphore(c->dev, &smi, NULL, &c->semAcq2[i][k]) != VK_SUCCESS ||
                    vkCreateSemaphore(c->dev, &smi, NULL, &c->semRen2[i][k]) != VK_SUCCESS) {
                    seterr(c, "per-slot semaphore create", 0); goto fail;
                }
            }
        }
    }

    fprintf(stderr, "vk: create done %s\n", c->presentMode == VK_PRESENT_MODE_FIFO_KHR ? "FIFO" : "IMMEDIATE");
    {
        VkPhysicalDeviceProperties pp;
        vkGetPhysicalDeviceProperties(c->phys, &pp);
        const char *pmname = (c->presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR) ? "IMMEDIATE"
                           : (c->presentMode == VK_PRESENT_MODE_MAILBOX_KHR) ? "MAILBOX" : "FIFO";
        if (c->genOn)
            snprintf(c->note, sizeof(c->note), "vk %s %s %ux%u %u img gen %.3fHz",
                     pp.deviceName, pmname, c->extent.width, c->extent.height, c->nImages, c->outHz);
        else
            snprintf(c->note, sizeof(c->note), "vk %s %s %ux%u %u img",
                     pp.deviceName, pmname, c->extent.width, c->extent.height, c->nImages);
    }
    return c;

fail:
    if (err && errlen) snprintf(err, errlen, "%s", c->errmsg[0] ? c->errmsg : "wubu_vk_create failed");
    wubu_vk_destroy(c);
    return NULL;
}

void wubu_vk_destroy(wubu_vk *c) {
    if (!c) return;
    if (c->dev) {
        vkDeviceWaitIdle(c->dev);
        for (int i = 0; i < MAX_FRAMES_IN_FLIGHT; i++) {
            if (c->semAcquire[i]) vkDestroySemaphore(c->dev, c->semAcquire[i], NULL);
            if (c->semRender[i])  vkDestroySemaphore(c->dev, c->semRender[i], NULL);
            for (int k = 0; k < WUBU_MAX_SLOTS; k++) {
                if (c->semAcq2[i][k]) vkDestroySemaphore(c->dev, c->semAcq2[i][k], NULL);
                if (c->semRen2[i][k]) vkDestroySemaphore(c->dev, c->semRen2[i][k], NULL);
            }
            if (c->fence[i])      vkDestroyFence(c->dev, c->fence[i], NULL);
        }
        if (c->cmdPool) vkDestroyCommandPool(c->dev, c->cmdPool, NULL);
        destroy_swapchain(c);
        if (c->cad) wubu_cad_destroy(c->cad);
        for (int k = 0; k < MAX_FRAMES_IN_FLIGHT; k++) {
            if (c->statsStgPtr[k]) vkUnmapMemory(c->dev, c->statsStgMem[k]);
            if (c->statsStg[k]) vkDestroyBuffer(c->dev, c->statsStg[k], NULL);
            if (c->statsStgMem[k]) vkFreeMemory(c->dev, c->statsStgMem[k], NULL);
        }
        if (c->statsBuf) vkDestroyBuffer(c->dev, c->statsBuf, NULL);
        if (c->statsMem) vkFreeMemory(c->dev, c->statsMem, NULL);
        if (c->prevView) vkDestroyImageView(c->dev, c->prevView, NULL);
        if (c->prevImg) vkDestroyImage(c->dev, c->prevImg, NULL);
        if (c->prevMem) vkFreeMemory(c->dev, c->prevMem, NULL);
        if (c->mcfiPipe) vkDestroyPipeline(c->dev, c->mcfiPipe, NULL);
        if (c->tvPipe) vkDestroyPipeline(c->dev, c->tvPipe, NULL);
        if (c->tvLayout) vkDestroyPipelineLayout(c->dev, c->tvLayout, NULL);
        if (c->setLayoutT) vkDestroyDescriptorSetLayout(c->dev, c->setLayoutT, NULL);
        for (int k = 0; k < 3; k++) {
            VkImage *im = (k == 0) ? &c->demoImg : (k == 1) ? &c->prevRealImg : &c->pendingImg;
            VkDeviceMemory *mm = (k == 0) ? &c->demoMem : (k == 1) ? &c->prevRealMem : &c->pendingMem;
            VkImageView *vw = (k == 0) ? &c->demoView : (k == 1) ? &c->prevRealView : &c->pendingView;
            if (*vw) vkDestroyImageView(c->dev, *vw, NULL);
            if (*im) vkDestroyImage(c->dev, *im, NULL);
            if (*mm) vkFreeMemory(c->dev, *mm, NULL);
        }
        if (c->diffPipe) vkDestroyPipeline(c->dev, c->diffPipe, NULL);
        if (c->diffLayout) vkDestroyPipelineLayout(c->dev, c->diffLayout, NULL);
        if (c->setLayoutD) vkDestroyDescriptorSetLayout(c->dev, c->setLayoutD, NULL);
        if (c->rp) vkDestroyRenderPass(c->dev, c->rp, NULL);
        if (c->gfxPipe) vkDestroyPipeline(c->dev, c->gfxPipe, NULL);
        if (c->compPipe) vkDestroyPipeline(c->dev, c->compPipe, NULL);
        if (c->gfxLayout) vkDestroyPipelineLayout(c->dev, c->gfxLayout, NULL);
        if (c->compLayout) vkDestroyPipelineLayout(c->dev, c->compLayout, NULL);
        if (c->setLayoutC) vkDestroyDescriptorSetLayout(c->dev, c->setLayoutC, NULL);
        if (c->setLayoutG) vkDestroyDescriptorSetLayout(c->dev, c->setLayoutG, NULL);
        if (c->descPool) vkDestroyDescriptorPool(c->dev, c->descPool, NULL);
        if (c->sampNear) vkDestroySampler(c->dev, c->sampNear, NULL);
        if (c->sampLinear) vkDestroySampler(c->dev, c->sampLinear, NULL);
        if (c->yuy2View) vkDestroyImageView(c->dev, c->yuy2View, NULL);
        if (c->yuy2Img) vkDestroyImage(c->dev, c->yuy2Img, NULL);
        if (c->yuy2Mem) vkFreeMemory(c->dev, c->yuy2Mem, NULL);
        if (c->rgbaView) vkDestroyImageView(c->dev, c->rgbaView, NULL);
        if (c->rgbaImg) vkDestroyImage(c->dev, c->rgbaImg, NULL);
        if (c->rgbaMem) vkFreeMemory(c->dev, c->rgbaMem, NULL);
        if (c->stagingPtr) vkUnmapMemory(c->dev, c->stagingMem);
        if (c->staging) vkDestroyBuffer(c->dev, c->staging, NULL);
        if (c->stagingMem) vkFreeMemory(c->dev, c->stagingMem, NULL);
        vkDestroyDevice(c->dev, NULL);
    }
    if (c->surface && c->instance) vkDestroySurfaceKHR(c->instance, c->surface, NULL);
    if (c->instance) vkDestroyInstance(c->instance, NULL);
    free(c);
}

int wubu_vk_resize(wubu_vk *c, int width, int height) {
    if (!c || !c->dev) return 1;
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(c->phys, c->surface, &caps) != VK_SUCCESS) return 1;
    uint32_t w = caps.currentExtent.width, h = caps.currentExtent.height;
    if (w == 0 || h == 0 || w == UINT32_MAX) { w = (uint32_t)width; h = (uint32_t)height; }
    if (w == 0 || h == 0) return 0;   /* minimised: keep the current chain */
    if (w == c->extent.width && h == c->extent.height) return 0;
    vkDeviceWaitIdle(c->dev);
    uint32_t ow = c->extent.width, oh = c->extent.height;
    destroy_swapchain(c);
    int rc = make_swapchain(c, (int)w, (int)h);
    printf("vk: swapchain %ux%u -> %ux%u (requested %dx%d) rc=%d\n",
           ow, oh, c->extent.width, c->extent.height, width, height, rc);
    return rc;
}

int wubu_vk_frame(wubu_vk *c, const void *yuy2, int pitch, int fitMode, double *outPresentMs,
                   double srcTimeMsMs) {
    if (!c) return 1;
    if (!c->swap) return 2;
    if (c->genOn && c->outHz > 1.0) return frame_gen(c, yuy2, pitch, fitMode, outPresentMs, srcTimeMsMs);
    /*
     * NO GRID HERE. The render loop already waits on the swapchain's frame-retire
     * object (g_latWait) before calling in, which is the DXGI 1.3 pattern and is
     * itself a vblank pacer. Adding a second grid on top measured as latency 24.6 ms
     * against 1.6 ms before -- a full extra refresh, for a p95 gap that did not improve
     * (18.0 -> 17.7). The jitter is upstream of presentation, in capture arrival, so
     * that is where it has to be attacked.
     */
    /*
     * Drop surplus frames evenly (source 61.24 fps, panel 59.936 Hz). Returns 0 with no
     * GPU work spent; see grid_wait. No sleep and no hold, so latency is unchanged.
     */
    if (!grid_wait(c)) { if (outPresentMs) *outPresentMs = 0.0; return 0; }
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);

    uint32_t img = 0;
    VkResult r = vkAcquireNextImageKHR(c->dev, c->swap, 100000000ULL,
                                       c->semAcquire[c->frame], VK_NULL_HANDLE, &img);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) return 1;
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { seterr(c, "vkAcquireNextImageKHR", (int)r); return 2; }
    c->lastImage = img;

    vkWaitForFences(c->dev, 1, &c->fence[c->frame], VK_TRUE, 100000000ULL);
    vkResetFences(c->dev, 1, &c->fence[c->frame]);

    /*
     * CADENCE: the fence just waited on belongs to the frame that used THIS slot,
     * so its stats copy has landed and reading it now cannot race the GPU. That
     * is a two-frame-old measurement -- irrelevant for a rate measured over ~30
     * frames, and it keeps the read off the critical path (no extra wait).
     */
    if (c->frameNo >= MAX_FRAMES_IN_FLIGHT) {
        const uint32_t *st = (const uint32_t *)c->statsStgPtr[c->frame];
        int bw = (c->srcW + 15) / 16, bh = (c->srcH + 15) / 16;
        int nblocks = bw * bh;
        double maxd  = (double)st[0] / 256.0;
        double meand = nblocks ? ((double)st[1] / 256.0) / (double)nblocks : 0.0;
        LARGE_INTEGER qn;
        QueryPerformanceCounter(&qn);
        wubu_cad_result cr;
        /* Identity is known exactly (the capture thread hashed the frame), so the
           cadence is told rather than asked. This keeps a 60 fps source at period 1
           and stops the F1 chain holding real frames to interpolate. */
        wubu_cad_frame_id(c->cad, c->srcDup, (double)qn.QuadPart / (double)f.QuadPart, &cr);
        c->content.isNew        = cr.isNew;
        c->content.period       = cr.period;
        c->content.held         = cr.held;
        c->content.contentHz    = cr.contentHz;
        c->content.line         = cr.line;
        c->content.maxBlockDiff = maxd;
        c->content.meanBlockDiff= meand;
    }

    /* tight copy: the device may hand us padded rows */
    if (!pitch || pitch == c->srcW * 2) {
        memcpy(c->stagingPtr, yuy2, (size_t)c->srcBytes);
    } else {
        for (int y = 0; y < c->srcH; y++)
            memcpy((uint8_t *)c->stagingPtr + (size_t)y * c->srcW * 2,
                   (const uint8_t *)yuy2 + (size_t)y * pitch, (size_t)c->srcW * 2);
    }

    VkCommandBuffer cb = c->cmd[c->frame];
    vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb, &bi);

    /* staging written by host -> transfer read */
    VkBufferMemoryBarrier bb;
    memset(&bb, 0, sizeof(bb));
    bb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    bb.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
    bb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    bb.srcQueueFamilyIndex = bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bb.buffer = c->staging;
    bb.offset = 0;
    bb.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 1, &bb, 0, NULL);

    /* stats must start at zero for this frame's atomics */
    vkCmdFillBuffer(cb, c->statsBuf, 0, 16, 0);
    {
        VkMemoryBarrier mb;
        memset(&mb, 0, sizeof(mb));
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }

    /* yuy2 image UNDEFINED/GENERAL -> TRANSFER_DST (first use discards old layout) */
    {
        VkImageMemoryBarrier ib;
        memset(&ib, 0, sizeof(ib));
        ib.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.image = c->yuy2Img;
        ib.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ib.subresourceRange.levelCount = 1;
        ib.subresourceRange.layerCount = 1;
        ib.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, NULL, 0, NULL, 1, &ib);
    }

    VkBufferImageCopy region;
    memset(&region, 0, sizeof(region));
    region.bufferOffset = 0;
    region.bufferRowLength = 0;      /* tight */
    region.bufferImageHeight = 0;
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = 1;
    region.imageExtent.width = (uint32_t)(c->srcW / 2);
    region.imageExtent.height = (uint32_t)c->srcH;
    region.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(cb, c->staging, c->yuy2Img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    /* -> compute read */
    {
        VkImageMemoryBarrier ib;
        memset(&ib, 0, sizeof(ib));
        ib.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        ib.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.image = c->yuy2Img;
        ib.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ib.subresourceRange.levelCount = 1;
        ib.subresourceRange.layerCount = 1;
        ib.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        ib.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, NULL, 0, NULL, 1, &ib);
    }

    /* rgba image -> GENERAL for storage write */
    {
        VkImageMemoryBarrier ib;
        memset(&ib, 0, sizeof(ib));
        ib.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.image = c->rgbaImg;
        ib.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ib.subresourceRange.levelCount = 1;
        ib.subresourceRange.layerCount = 1;
        ib.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, NULL, 0, NULL, 1, &ib);
    }

    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->compPipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->compLayout, 0, 1, &c->descC, 0, NULL);
    vkCmdDispatch(cb, (uint32_t)((c->srcW + 7) / 8), (uint32_t)((c->srcH + 7) / 8), 1);

    /* DIFF PASS: how different is this frame from the previous one? Runs in the
       same compute queue right after the decode, while the rgba image is still in
       GENERAL (legal to sample), so it costs one extra barrier, not one extra
       frame of latency. */
    {
        VkMemoryBarrier mb;
        memset(&mb, 0, sizeof(mb));
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->diffPipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->diffLayout, 0, 1, &c->descD, 0, NULL);
    vkCmdDispatch(cb, (uint32_t)((c->srcW + 15) / 16), (uint32_t)((c->srcH + 15) / 16), 1);

    /* compute write -> fragment read */
    {
        VkImageMemoryBarrier ib;
        memset(&ib, 0, sizeof(ib));
        ib.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        ib.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        ib.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.image = c->rgbaImg;
        ib.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ib.subresourceRange.levelCount = 1;
        ib.subresourceRange.layerCount = 1;
        ib.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        ib.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
    }

    /*
     * F1 TV DEMO CHAIN.
     *
     * The cadence decides whether interpolation is honest: with period >= 2 the
     * content is genuinely slower than the output (A A B B), so on the tick a new
     * frame arrives we show mid(prevReal, new) and hold the new frame; on its
     * duplicate tick we show that held frame. Two identical 60 fps frames are
     * never blended, because that is not interpolation, it is a smear.
     *
     * The sharpen/colour half runs whenever the mode is on -- that is the part
     * that makes the picture "pop" and it costs the same either way.
     */
    c->demoBlend = 0;
    c->demoUsePending = 0;
    int tvCopyPending = 0, tvCopyPrev = 0;
    if (c->demoOn || c->osdUntil > 0.0) {
        /*
         * WUBU_FORCE_BLEND=1 drives the interpolation on 60 fps content on purpose,
         * alternating the two branches (blend tick / held-frame tick). The result is
         * supposed to look like a smear -- two genuinely different frames averaged --
         * because that is what proves the path runs and writes every pixel. It is a
         * test switch, not a mode.
         */
        int forced = getenv("WUBU_FORCE_BLEND") != NULL;
        /* Interpolation is a property of the TV demo, not of the pill: an OSD-only
           frame must never be a blend of two real frames. */
        int steady = c->demoOn && (forced || ((c->frameNo >= MAX_FRAMES_IN_FLIGHT) && (c->content.period >= 2)));
        if (steady) {
            if (forced) {
                if ((c->frameNo & 1) == 0)      c->demoBlend = 1;
                else if (c->pendingValid)       c->demoUsePending = 1;
            } else if (c->content.isNew)        c->demoBlend = 1;
            else if (c->pendingValid)           c->demoUsePending = 1;
        }

        VkImageMemoryBarrier db;
        memset(&db, 0, sizeof(db));
        db.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        db.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        db.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        db.srcQueueFamilyIndex = db.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        db.image = c->demoImg;
        db.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        db.subresourceRange.levelCount = 1;
        db.subresourceRange.layerCount = 1;
        db.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &db);

        float pc2[8];
        /* OSD-only frames (demo off) go through the same pass, so they must not also
           apply the television look: neutral sharpen and unity saturation. */
        float tv_sh = c->demoOn ? c->tvSharpen : 0.0f;
        float tv_sa = c->demoOn ? c->tvSat : 1.0f;
        pc2[0] = 0.5f; pc2[1] = tv_sh; pc2[2] = tv_sa; pc2[3] = c->demoBlend ? 1.0f : 0.0f;
        osd_rect(c, &pc2[4]);
        if (!c->demoOn && ((c->frameNo % 30) == 0))
            fprintf(stderr, "osd: draw rect x=%.0f y=%.0f w=%.0f h=%.0f  (demo off, osdUntil-now=%.2fs)\n",
                    pc2[4], pc2[5], pc2[6], pc2[7], c->osdUntil - qpc_dbl());
        VkDescriptorSet tset = c->demoUsePending ? c->descT2 : c->descT1;
        osd_layout_once(c, cb);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->tvPipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->tvLayout, 0, 1, &tset, 0, NULL);
        vkCmdPushConstants(cb, c->tvLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 32, pc2);
        vkCmdDispatch(cb, (uint32_t)((c->srcW + 7) / 8), (uint32_t)((c->srcH + 7) / 8), 1);

        /* demo output -> sampleable by the blit */
        VkImageMemoryBarrier eb;
        memset(&eb, 0, sizeof(eb));
        eb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        eb.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        eb.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        eb.srcQueueFamilyIndex = eb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        eb.image = c->demoImg;
        eb.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        eb.subresourceRange.levelCount = 1;
        eb.subresourceRange.layerCount = 1;
        eb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        eb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &eb);

        /* hold the new frame, or promote the held frame to prevReal */
        if (c->demoBlend)      tvCopyPending = 1;
        else if (c->demoUsePending) tvCopyPrev = 1;

        if (tvCopyPending) {
            VkImageMemoryBarrier cb2[2];
            memset(cb2, 0, sizeof(cb2));
            cb2[0].sType = cb2[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            cb2[0].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            cb2[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            cb2[0].srcQueueFamilyIndex = cb2[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            cb2[0].image = c->rgbaImg;
            cb2[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            cb2[0].subresourceRange.levelCount = 1;
            cb2[0].subresourceRange.layerCount = 1;
            cb2[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            cb2[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            cb2[1] = cb2[0];
            cb2[1].image = c->pendingImg;
            cb2[1].oldLayout = c->pendingValid ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                               : VK_IMAGE_LAYOUT_UNDEFINED;
            cb2[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            cb2[1].srcAccessMask = 0;
            cb2[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, cb2);
            VkImageCopy ic2;
            memset(&ic2, 0, sizeof(ic2));
            ic2.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            ic2.srcSubresource.layerCount = 1;
            ic2.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            ic2.dstSubresource.layerCount = 1;
            ic2.extent.width = (uint32_t)c->srcW;
            ic2.extent.height = (uint32_t)c->srcH;
            ic2.extent.depth = 1;
            vkCmdCopyImage(cb, c->rgbaImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           c->pendingImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic2);
            VkImageMemoryBarrier back2;
            memset(&back2, 0, sizeof(back2));
            back2.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            back2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            back2.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            back2.srcQueueFamilyIndex = back2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            back2.image = c->pendingImg;
            back2.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            back2.subresourceRange.levelCount = 1;
            back2.subresourceRange.layerCount = 1;
            back2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            back2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &back2);
            c->pendingValid = 1;
        }
        if (tvCopyPrev) {
            VkImageMemoryBarrier pr[2];
            memset(pr, 0, sizeof(pr));
            pr[0].sType = pr[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            pr[0].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            pr[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            pr[0].srcQueueFamilyIndex = pr[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pr[0].image = c->pendingImg;
            pr[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            pr[0].subresourceRange.levelCount = 1;
            pr[0].subresourceRange.layerCount = 1;
            pr[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            pr[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            pr[1] = pr[0];
            pr[1].image = c->prevRealImg;
            pr[1].oldLayout = c->prevRealValid ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                               : VK_IMAGE_LAYOUT_UNDEFINED;
            pr[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            pr[1].srcAccessMask = 0;
            pr[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, pr);
            VkImageCopy ic3;
            memset(&ic3, 0, sizeof(ic3));
            ic3.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            ic3.srcSubresource.layerCount = 1;
            ic3.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            ic3.dstSubresource.layerCount = 1;
            ic3.extent.width = (uint32_t)c->srcW;
            ic3.extent.height = (uint32_t)c->srcH;
            ic3.extent.depth = 1;
            vkCmdCopyImage(cb, c->pendingImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           c->prevRealImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic3);
            VkImageMemoryBarrier back3[2];
            memset(back3, 0, sizeof(back3));
            back3[0].sType = back3[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            back3[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            back3[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            back3[0].srcQueueFamilyIndex = back3[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            back3[0].image = c->pendingImg;
            back3[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            back3[0].subresourceRange.levelCount = 1;
            back3[0].subresourceRange.layerCount = 1;
            back3[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            back3[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            back3[1] = back3[0];
            back3[1].image = c->prevRealImg;
            back3[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            back3[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 2, back3);
            c->prevRealValid = 1;
        }
    }

    /* letterbox maths: NDC scale/offset of the video quad */
    float bw = (float)c->extent.width, bh = (float)c->extent.height;
    float sw = 1.0f, sh = 1.0f, ox = 0.0f, oy = 0.0f;
    if (fitMode) {
        float sx = bw / (float)c->srcW, sy = bh / (float)c->srcH;
        float sc = (sx < sy) ? sx : sy;
        sw = ((float)c->srcW * sc) / bw;
        sh = ((float)c->srcH * sc) / bh;
        ox = 0.0f; oy = 0.0f;           /* quad is already centred at origin */
    }
    float pc[4] = { sw, sh, ox, oy };

    VkRenderPassBeginInfo rbi;
    memset(&rbi, 0, sizeof(rbi));
    rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rbi.renderPass = c->rp;
    rbi.framebuffer = c->fbufs[img];
    rbi.renderArea.extent = c->extent;
    VkClearValue clear;
    memset(&clear, 0, sizeof(clear));
    clear.color.float32[3] = 1.0f;
    rbi.clearValueCount = 1;
    rbi.pClearValues = &clear;
    vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport vp;
    memset(&vp, 0, sizeof(vp));
    vp.width = bw; vp.height = bh; vp.maxDepth = 1.0f;
    VkRect2D scissor;
    memset(&scissor, 0, sizeof(scissor));
    scissor.extent = c->extent;
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &scissor);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c->gfxPipe);
    /*
     * descG  binding 0 is rgbaView (the raw decode).
     * descG2 binding 0 is demoView  (what tv.comp wrote).
     *
     * The OSD pill is composited into demoImg by the pass above, so this choice has to
     * follow "did the pass run", not "is the demo on". Keying it off demoOn alone drew
     * the pill into an image nobody sampled -- which is exactly why F2's OSD never
     * appeared while F1's did.
     */
    int tvRan = (c->demoOn || c->osdUntil > 0.0);
    VkDescriptorSet blitSet = tvRan ? c->descG2 : c->descG;
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c->gfxLayout, 0, 1, &blitSet, 0, NULL);
    vkCmdPushConstants(cb, c->gfxLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, 16, pc);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRenderPass(cb);

    /* stats -> host-visible staging for this slot */
    {
        VkMemoryBarrier mb;
        memset(&mb, 0, sizeof(mb));
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
        VkBufferCopy bc;
        bc.srcOffset = 0; bc.dstOffset = 0; bc.size = 16;
        vkCmdCopyBuffer(cb, c->statsBuf, c->statsStg[c->frame], 1, &bc);
    }

    /* this frame becomes "previous" for the next diff. The rgba image is left in
       TRANSFER_SRC at frame end; the decode's UNDEFINED -> GENERAL barrier discards
       it next frame, which is exactly right because it is about to be rewritten. */
    {
        VkImageMemoryBarrier ib[2];
        memset(ib, 0, sizeof(ib));
        ib[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        ib[0].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ib[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        ib[0].srcQueueFamilyIndex = ib[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib[0].image = c->rgbaImg;
        ib[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ib[0].subresourceRange.levelCount = 1;
        ib[0].subresourceRange.layerCount = 1;
        ib[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        ib[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

        ib[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        ib[1].oldLayout = (c->frameNo == 0) ? VK_IMAGE_LAYOUT_UNDEFINED
                                            : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ib[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        ib[1].srcQueueFamilyIndex = ib[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib[1].image = c->prevImg;
        ib[1].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ib[1].subresourceRange.levelCount = 1;
        ib[1].subresourceRange.layerCount = 1;
        ib[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;

        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, ib);

        VkImageCopy ic;
        memset(&ic, 0, sizeof(ic));
        ic.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ic.srcSubresource.layerCount = 1;
        ic.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ic.dstSubresource.layerCount = 1;
        ic.extent.width = (uint32_t)c->srcW;
        ic.extent.height = (uint32_t)c->srcH;
        ic.extent.depth = 1;
        vkCmdCopyImage(cb, c->rgbaImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       c->prevImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);

        /* back to sampled for the next frame's diff pass */
        VkImageMemoryBarrier back;
        memset(&back, 0, sizeof(back));
        back.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        back.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        back.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        back.srcQueueFamilyIndex = back.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        back.image = c->prevImg;
        back.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        back.subresourceRange.levelCount = 1;
        back.subresourceRange.layerCount = 1;
        back.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        back.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &back);
    }

    vkEndCommandBuffer(cb);

    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &c->semAcquire[c->frame];
    si.pWaitDstStageMask = &waitStage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &c->semRender[c->frame];
    r = vkQueueSubmit(c->queue, 1, &si, c->fence[c->frame]);
    if (r != VK_SUCCESS) { seterr(c, "vkQueueSubmit", (int)r); return 2; }

    VkPresentInfoKHR pi;
    memset(&pi, 0, sizeof(pi));
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &c->semRender[c->frame];
    pi.swapchainCount = 1;
    pi.pSwapchains = &c->swap;
    pi.pImageIndices = &img;

    QueryPerformanceCounter(&t0);
    r = vkQueuePresentKHR(c->queue, &pi);
    QueryPerformanceCounter(&t1);
    if (outPresentMs) *outPresentMs = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart;

    c->frameNo++;
    c->frame = (c->frame + 1) % MAX_FRAMES_IN_FLIGHT;
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) return 1;
    if (r != VK_SUCCESS) { seterr(c, "vkQueuePresentKHR", (int)r); return 2; }
    c->presents++;
    if ((c->presents % 120) == 0)
        fprintf(stderr, "dir: presented %llu  surplus-dropped %llu  repeats-held %llu"
                        "  (%.1f%% dropped)\n",
                c->presentedGate, c->dropSurplus, c->dupHeld,
                (c->presentedGate + c->dropSurplus)
                    ? 100.0 * (double)c->dropSurplus / (double)(c->presentedGate + c->dropSurplus)
                    : 0.0);
    return 0;
}


static int frame_gen(wubu_vk *c, const void *yuy2, int pitch, int fitMode, double *outPresentMs,
                     double srcTimeMsMs) {
    LARGE_INTEGER freq, qn;
    QueryPerformanceFrequency(&freq);
    VkResult r;
    double presMs = 0.0;
    static int dbg = 0;
    /* first few frames AND every 30th after that: the stall only develops later, and
       tracing only the start hid it. */
    int trace = (dbg < 4) || ((c->frameNo % 30) == 0);
    if (dbg < 4) dbg++;
    if (trace) fprintf(stderr, "gen[%d]: enter frame=%u dt=%.1fms\n", dbg, c->frameNo,
                       (c->genLastT > 0.0) ? (qpc_dbl() - c->genLastT) * 1000.0 : 0.0);

    /*
     * NO WAIT HERE. The previous call already waited for and reset this fence as its
     * last act, and nothing signals it between calls -- so waiting again blocks until
     * the 100 ms timeout fires, every single frame. Measured: that alone pinned the
     * whole app at 8.7 fps with every stage inside the module reporting <2 ms, which
     * is exactly why it looked like a capture stall. Reset only (harmless if already
     * unsignalled) and let the submit below signal it.
     */
    vkResetFences(c->dev, 1, &c->fence[c->frame]);

    /* cadence readback, same slot-guaranteed rule as the normal path */
    if (c->frameNo >= MAX_FRAMES_IN_FLIGHT) {
        const uint32_t *st = (const uint32_t *)c->statsStgPtr[c->frame];
        int bw = (c->srcW + 15) / 16, bh = (c->srcH + 15) / 16, nblocks = bw * bh;
        double maxd = (double)st[0] / 256.0;
        double meand = nblocks ? ((double)st[1] / 256.0) / (double)nblocks : 0.0;
        QueryPerformanceCounter(&qn);
        wubu_cad_result cr;
        wubu_cad_frame_id(c->cad, c->srcDup, (double)qn.QuadPart / (double)freq.QuadPart, &cr);
        c->content.isNew         = cr.isNew;
        c->content.period        = cr.period;
        c->content.held          = cr.held;
        c->content.contentHz     = cr.contentHz;
        c->content.line          = cr.line;
        c->content.maxBlockDiff  = maxd;
        c->content.meanBlockDiff = meand;
    }

    if (!pitch || pitch == c->srcW * 2) {
        memcpy(c->stagingPtr, yuy2, (size_t)c->srcBytes);
    } else {
        for (int y = 0; y < c->srcH; y++)
            memcpy((uint8_t *)c->stagingPtr + (size_t)y * c->srcW * 2,
                   (const uint8_t *)yuy2 + (size_t)y * pitch, (size_t)c->srcW * 2);
    }

    /* ---- pass 1: staging -> decode -> diff (no present) ---- */
    VkCommandBuffer cb = c->cmd[c->frame];
    vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb, &bi);

    {
        VkBufferMemoryBarrier bb;
        memset(&bb, 0, sizeof(bb));
        bb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        bb.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
        bb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        bb.srcQueueFamilyIndex = bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bb.buffer = c->staging; bb.offset = 0; bb.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, NULL, 1, &bb, 0, NULL);
    }
    vkCmdFillBuffer(cb, c->statsBuf, 0, 16, 0);
    {
        VkMemoryBarrier mb;
        memset(&mb, 0, sizeof(mb));
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
    {
        VkImageMemoryBarrier ib;
        memset(&ib, 0, sizeof(ib));
        ib.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.image = c->yuy2Img;
        ib.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ib.subresourceRange.levelCount = 1;
        ib.subresourceRange.layerCount = 1;
        ib.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, NULL, 0, NULL, 1, &ib);
    }
    {
        VkBufferImageCopy region;
        memset(&region, 0, sizeof(region));
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.layerCount = 1;
        region.imageExtent.width = (uint32_t)(c->srcW / 2);
        region.imageExtent.height = (uint32_t)c->srcH;
        region.imageExtent.depth = 1;
        vkCmdCopyBufferToImage(cb, c->staging, c->yuy2Img,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    }
    {
        VkImageMemoryBarrier ib;
        memset(&ib, 0, sizeof(ib));
        ib.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        ib.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.image = c->yuy2Img;
        ib.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ib.subresourceRange.levelCount = 1;
        ib.subresourceRange.layerCount = 1;
        ib.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        ib.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, NULL, 0, NULL, 1, &ib);
    }
    /* rgba: build this frame's real image */
    {
        VkImageMemoryBarrier ib;
        memset(&ib, 0, sizeof(ib));
        ib.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.image = c->rgbaImg;
        ib.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ib.subresourceRange.levelCount = 1;
        ib.subresourceRange.layerCount = 1;
        ib.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, NULL, 0, NULL, 1, &ib);
    }
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->compPipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->compLayout, 0, 1, &c->descC, 0, NULL);
    vkCmdDispatch(cb, (uint32_t)((c->srcW + 7) / 8), (uint32_t)((c->srcH + 7) / 8), 1);

    {
        VkMemoryBarrier mb;
        memset(&mb, 0, sizeof(mb));
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->diffPipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->diffLayout, 0, 1, &c->descD, 0, NULL);
    vkCmdDispatch(cb, (uint32_t)((c->srcW + 15) / 16), (uint32_t)((c->srcH + 15) / 16), 1);

    {
        VkMemoryBarrier mb;
        memset(&mb, 0, sizeof(mb));
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
    {
        VkBufferCopy bc2;
        bc2.srcOffset = 0; bc2.dstOffset = 0; bc2.size = 16;
        vkCmdCopyBuffer(cb, c->statsBuf, c->statsStg[c->frame], 1, &bc2);
    }
    /* rgba -> SRO for this frame's slot passes */
    {
        VkImageMemoryBarrier ib;
        memset(&ib, 0, sizeof(ib));
        ib.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        ib.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        ib.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.image = c->rgbaImg;
        ib.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ib.subresourceRange.levelCount = 1;
        ib.subresourceRange.layerCount = 1;
        ib.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        ib.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
    }
    vkEndCommandBuffer(cb);

    {
        VkSubmitInfo si;
        memset(&si, 0, sizeof(si));
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        r = vkQueueSubmit(c->queue, 1, &si, c->fence[c->frame]);
        if (r != VK_SUCCESS) { seterr(c, "vkQueueSubmit(decode)", (int)r); return 2; }
    }
    {
        LARGE_INTEGER a0, a1;
        QueryPerformanceCounter(&a1);
        a0 = a1;
        vkWaitForFences(c->dev, 1, &c->fence[c->frame], VK_TRUE, 100000000ULL);
        vkResetFences(c->dev, 1, &c->fence[c->frame]);
        QueryPerformanceCounter(&a1);
        if (trace) fprintf(stderr, "gen[%d]: decode wait %.2fms\n", dbg,
                           (double)(a1.QuadPart - a0.QuadPart) * 1000.0 / (double)freq.QuadPart);
    }

    /* ---- how many output frames does this source interval owe? ---- */
    QueryPerformanceCounter(&qn);
    double now = (double)qn.QuadPart / (double)freq.QuadPart;
    /*
     * THE SOURCE RATE IS MEASURED, NEVER ASSUMED.
     *
     * Hardcoding 60 here would be wrong for every other source: a 30 fps console
     * stream, a 24 fps film, a 120 fps game. The interval between real frames is
     * the source period, smoothed so one late frame does not move a slot.
     */
    /*
     * SOURCE INTERVAL = the gap between CAPTURE ARRIVALS, when the app can tell us.
     * Using the gap between our own calls is wrong by construction: this function
     * blocks to space frames on refreshes, so its call gap is source + our waiting,
     * and feeding that back inflated the ratio (measured: source "52 fps", ratio
     * 1.94 and 120 fps presented on a 100 Hz panel -- over-production, then more
     * waiting). The arrival stamp is independent of anything the presenter does.
     */
    double dt = 0.0;
    if (srcTimeMsMs > 0.0) {
        /*
         * Snapshot BEFORE overwriting genLastSrc. Reading it afterwards gives
         * prevArr == cur, the phase condition cur > prev + 1 ms never holds, alpha
         * pins at 1.0 and nothing is interpolated -- measured as "interp 0%,
         * phstep 0.000" on a 100 Hz panel, i.e. exactly the judder this work is
         * meant to remove.
         */
        double prevArrival = c->genLastSrc;
        if (c->genLastSrc > 0.0) {
            double iv = (srcTimeMsMs - c->genLastSrc) * 0.001;
            if (iv > 0.002 && iv < 0.5) dt = iv;
        }
        c->genLastSrc = srcTimeMsMs;
        if (prevArrival > 0.0) c->genPrevArr = prevArrival;
    }
    if (dt <= 0.0) dt = (c->genLastT > 0.0) ? (now - c->genLastT) : 0.0;
    c->genLastT = now;
    if (dt > 0.0 && dt < 0.5) {
        c->genSrcMs = (c->genSrcMs > 0.0) ? (c->genSrcMs * 0.9 + dt * 100.0) : dt * 1000.0;
    } else if (dt >= 0.5) {
        /* a long gap (mode set, stall, window drag) must not be paid back as frames */
        dt = (c->genSrcMs > 0.0) ? c->genSrcMs / 1000.0 : 1.0 / 60.0;
    }
    if (dt <= 0.0) dt = (c->genSrcMs > 0.0) ? c->genSrcMs / 1000.0 : 1.0 / 60.0;
    /*
     * Ratio-generic slot cap: ceil(panel / source) + 1, so 100/60 -> 3, 120/60 -> 3,
     * 144/60 -> 4, 144/30 -> 6, 240/60 -> 5. The accumulator holds the exact
     * average (1.667, 2.0, 2.4, 4.8, 4.0 ...), the cap only bounds the burst after
     * a gap so the swapchain queue cannot be flooded.
     */
    double srcHz = (c->genSrcMs > 0.0) ? 1000.0 / c->genSrcMs : 60.0;
    c->genCap = (int)(c->outHz / (srcHz > 1.0 ? srcHz : 1.0) + 1.999);
    if (c->genCap < 2) c->genCap = 2;
    if (c->genCap > 8) c->genCap = 8;
    c->genAcc += c->outHz * dt;
    int slots = (int)c->genAcc;
    /*
     * CAP THE BURST. outHz/srcHz = 1.667, so two presents per source frame is the
     * largest honest burst; letting a long gap accumulate into 4 presents over-fills
     * the swapchain queue, every present then blocks, the loop slows, the next gap
     * is longer, and the accumulator asks for more again -- a feedback loop that
     * measured 8.7 fps. The accumulator still holds the long-run average, so the
     * extra frames are spread over the following source frames instead of bursting.
     */
    if (slots < 1) slots = 1;
    if (slots > c->genCap) slots = c->genCap;
    c->genAcc -= (double)slots;
    if (trace) fprintf(stderr, "gen[%d]: slots=%d acc=%.3f dt=%.2fms\n", dbg, slots, c->genAcc, dt * 1000.0);

    float bwf = (float)c->extent.width, bhf = (float)c->extent.height;
    float sw = 1.0f, sh = 1.0f;
    if (fitMode) {
        float sx = bwf / (float)c->srcW, sy = bhf / (float)c->srcH;
        float sc = (sx < sy) ? sx : sy;
        sw = ((float)c->srcW * sc) / bwf;
        sh = ((float)c->srcH * sc) / bhf;
    }

    /*
     * PHASE, NOT SLOT INDEX.
     *
     * alpha = (slot+1)/slots restarts every source frame, so at a ratio like
     * 100/60 (frames emitted in a 2,3,2,3 pattern) the displayed motion takes a
     * big step then a small one -- the same judder it was meant to remove. Each
     * OUTPUT refresh advances presentation time by one panel period, i.e. by
     * srcMs/panelMs = 1/ratio in units of the prevReal->cur interval, so keep that
     * ramp and clamp at 1.0 (the newest real frame). Whenever a new real frame
     * becomes the interpolation source, the phase drops by one interval.
     */
    {
        double ratio = (srcHz > 1.0) ? (c->outHz / srcHz) : 1.0;
        if (ratio < 1.0) ratio = 1.0;
        double step = 1.0 / ratio;
        if (!c->prevRealValid) c->genPhase = 1.0;
        if (c->genPhase > 1.5 || c->genPhase < 0.0) c->genPhase = step;   /* resync after a gap */

        /*
         * PRESENT ON SCHEDULE, ONE PER REFRESH.
         *
         * Measured before this: pace 16.25 ms, sd 2.01, only 3% of presents inside a
         * quarter-refresh of the panel period -- because both slots were submitted
         * back-to-back and then the app slept until the next source frame. With
         * MAILBOX the second submit replaces the first in the queue, so a generated
         * frame was simply thrown away and the picture still stepped every 16 ms.
         *
         * So each generated frame waits for its own slot deadline and is presented
         * one panel period after the previous. That is what turns "100 fps on
         * average" into 100 frames each landing on its own refresh.
         */
        double panelMs = (c->outHz > 1.0) ? 1000.0 / c->outHz : 10.0;
        /*
         * MINIMUM SPACING OF ONE REFRESH between presents.
         *
         * Deadlines tracked against a running counter drifted behind the real clock
         * (the source interval is 16.67 ms and the panel is 10 ms, so the counter is
         *   late and every second slot fired instantly). The measurement showed the
         * consequence exactly: mean interval 10.01 ms -- correct on average -- with
         * sd 5.98 and only 21% of presents on the beat, i.e. pairs 0.3 ms apart then
         * a 20 ms hole. That is the stutter.
         *
         * So the rule is stated as a spacing instead: a present may not happen until
         * one refresh (minus a small tolerance) has passed since the last one. If the
         * accumulator owes two frames they come out 10 ms apart, and the next source
         * frame simply waits the remainder of its own slot.
         */
        double minGap = panelMs * 0.9;

        for (int sl = 0; sl < slots; sl++) {
        {
            for (;;) {
                if (c->lastPresT <= 0.0) break;
                double since = (qpc_dbl() - c->lastPresT) * 1000.0;
                if (since >= minGap) break;
                double rem = minGap - since;
                if (rem > 2.0) Sleep(1);
                else if (rem > 0.4) Sleep(0);
                else YieldProcessor();
            }
        }
        c->genPhase += step;
        if (c->genPhase > 2.0) c->genPhase = 1.0;
        {
            double pt = qpc_dbl();
            double pm = (c->outHz > 1.0) ? 1000.0 / c->outHz : 10.0;
            if (c->lastPresT > 0.0) {
                double iv = (pt - c->lastPresT) * 1000.0;
                if (iv < 500.0) {
                    c->paceN++; c->paceSum += iv; c->paceSum2 += iv * iv;
                    if (iv > c->paceMax) c->paceMax = iv;
                    if (iv > pm * 0.75 && iv < pm * 1.25) c->paceOn++;
                }
            }
            c->lastPresT = pt;
        }
        /*
         * The LAST slot of every source frame is the real frame itself.
         *
         * The ramp alone could hand a mid-position to a frame that only earned one
         * slot, so ~1/3 of the captured frames were never displayed at all and their
         * content only appeared inside a blend. Every captured frame must reach the
         * panel; generated frames fill the gaps between them, never replace them.
         */
        /*
         * PHASE FROM THE CLOCK, not from a per-interval ramp.
         *
         * A ramp that restarts at every captured frame makes content time advance
         * unevenly: a two-slot interval walks 0.6 of an interval then 0.4, while a
         * one-slot interval walks a whole interval in one refresh. The display is
         * then fed 10 ms, 10 ms, 3 ms, 20 ms of motion -- judder, and it reads as
         * WORSE than plain 60 fps even though 100 images per second are going out.
         *
         * Content time should advance one refresh's worth per refresh. With one
         * source interval of lag (so both bracketing frames exist), the position
         * between prevReal and cur is just how far the WALL CLOCK has moved since
         * those two frames arrived:
         *
         *     alpha = (now - I - prevArrival) / (curArrival - prevArrival)
         *
         * At curArrival alpha is 0 (shows prevReal), one refresh later it is
         * refresh/interval, and by the time the next frame lands it has reached 1.0
         * exactly as the pair shifts -- continuous, uniform, and no captured frame is
         * ever skipped. This is what a video player does for 60 -> 100 Hz.
         */
        double alpha = 1.0;
        {
            double I = c->genSrcMs;
            double cur = c->genLastSrc, prv = c->genPrevArr;
            if (c->prevRealValid && I > 1.0 && cur > prv + 1.0) {
                double contentMs = qpc_dbl() * 1000.0 - I;   /* one interval of lag */
                alpha = (contentMs - prv) / (cur - prv);
                if (alpha < 0.0) alpha = 0.0;
                if (alpha > 1.0) alpha = 1.0;
            }
        }
        /*
         * MOTION GATE. Blend = double image on anything that moves.
         *
         * A plain mix(prev, cur, a) is only a fair interpolation when the two frames
         * are nearly the same picture. On a strafing character they are 16.7 ms
         * apart, so the mix prints the character twice -- measured as the heavy
         * ghosting that made the output feel slower than the 60 fps it came from.
         *
         * The cadence module already measures how much of the frame changed
         * (maxBlockDiff over 16x16 blocks). Above the gate, blending buys nothing
         * visually (fast motion masks judder, which is why film still works at 24)
         * and costs a smear, so the real frame is presented instead. Below it -- slow
         * pans, camera moves, static UI -- blending is clean and genuinely smooth.
         */
        double motion = c->content.maxBlockDiff;
        /*
         * The interpolator carries its own reliability test (bilateral SAD + an
         * occlusion check), so it does not need a pre-gate: where the motion is
         * untrustworthy it returns the plain frame by construction. The old
         * motionGate below only guards the naive mix fallback used when the mcfi
         * pipeline could not be created.
         */
        int wantBlend = (alpha < 0.999) && c->prevRealValid;
        int blend = wantBlend && (!c->mcfiPipe || !c->descM) && (motion < c->motionGate);
        c->presAll++;
        if (wantBlend) c->presBlend++;
        /* phase advance between consecutive presents -- the uniformity measure */
        if (c->aLast >= 0.0) {
            double d = alpha - c->aLast;
            if (d < 0.0) d += 1.0;      /* pair shifted: 0.9 -> 0.1 is a 0.2 step */
            if (d < 1.0) { c->aStepSum += d; c->aStepSum2 += d * d; c->aStepN++; }
        }
        c->aLast = alpha;

        uint32_t img = 0;
        LARGE_INTEGER q0, q1, q2, q3;
        QueryPerformanceCounter(&q0);
        if (slots > WUBU_MAX_SLOTS) slots = WUBU_MAX_SLOTS;
        VkSemaphore acqSem = c->semAcq2[c->frame][sl];
        VkSemaphore renSem = c->semRen2[c->frame][sl];
        r = vkAcquireNextImageKHR(c->dev, c->swap, 1000000000ULL,
                                  acqSem, VK_NULL_HANDLE, &img);
        QueryPerformanceCounter(&q1);
        if (r == VK_ERROR_OUT_OF_DATE_KHR) return 1;
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { seterr(c, "vkAcquireNextImageKHR(gen)", (int)r); return 2; }
        c->lastImage = img;

        VkCommandBuffer g = c->cmdGen[c->frame];
        vkResetCommandBuffer(g, 0);
        vkBeginCommandBuffer(g, &bi);

        /* demo image -> GENERAL */
        {
            VkImageMemoryBarrier ib;
            memset(&ib, 0, sizeof(ib));
            ib.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            /*
             * Track the layout instead of claiming UNDEFINED. The blit left this
             * image SHADER_READ_ONLY at the end of the previous frame; telling the
             * driver to discard it, with no read recorded in srcAccessMask, is a
             * write racing that blit -- the black flashes.
             */
            ib.oldLayout = c->demoLayout ? c->demoLayout : VK_IMAGE_LAYOUT_UNDEFINED;
            ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            ib.image = c->demoImg;
            ib.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            ib.subresourceRange.levelCount = 1;
            ib.subresourceRange.layerCount = 1;
            ib.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            vkCmdPipelineBarrier(g, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
        }
        float pcs[8];
        pcs[0] = (float)alpha; pcs[1] = c->tvSharpen; pcs[2] = c->tvSat; pcs[3] = blend ? 1.0f : 0.0f;
        osd_rect(c, &pcs[4]);   /* 0 width when nothing to show */
        osd_layout_once(c, g);
        /*
         * Two-stage presentation.
         *
         *   blend tick -> mcfi writes a genuinely interpolated frame into pending,
         *                 then tv reads pending and only applies sharpen/colour/OSD.
         *   real tick  -> tv reads the real frame directly (descT1, blend = 0).
         *
         * The old single-stage path mixed the two real frames itself; that is what
         * doubled the character. The interpolator decides per block whether the
         * motion it found is trustworthy, so a bad vector degrades to the plain
         * frame instead of smearing it.
         */
        VkDescriptorSet tset = c->descT1;
        int useInterp = wantBlend && c->mcfiPipe && c->descM && !c->mcfiOff;

        if (useInterp) {
            VkImageMemoryBarrier pb;
            memset(&pb, 0, sizeof(pb));
            pb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            /* Claim the layout the image is ACTUALLY in. Undefined told the driver to
               discard contents it might still be reading, which cost a full pipeline
               stall on some frames (measured stops down to 22 Hz). */
            pb.oldLayout = c->pendLayout ? c->pendLayout : VK_IMAGE_LAYOUT_UNDEFINED;
            pb.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            pb.srcQueueFamilyIndex = pb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pb.image = c->pendingImg;
            pb.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            pb.subresourceRange.levelCount = 1;
            pb.subresourceRange.layerCount = 1;
            pb.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            /*
             * srcAccessMask must name the read the tv pass performed last frame.
             * Leaving it 0 (write-after-read with no declared read) lets the mcfi
             * dispatch overwrite pending while the previous frame's compute pass is
             * still sampling it -- which shows up as a black or torn flash, not as
             * a validation error, because both are shader stages on one queue.
             */
            pb.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(g, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &pb);

            float mp2[8];
            memset(mp2, 0, sizeof(mp2));
            mp2[0] = (float)alpha;      /* time between prev and cur */
            mp2[1] = 4.0f;              /* search radius, must match R in mcfi.comp */
            vkCmdBindPipeline(g, VK_PIPELINE_BIND_POINT_COMPUTE, c->mcfiPipe);
            vkCmdBindDescriptorSets(g, VK_PIPELINE_BIND_POINT_COMPUTE, c->tvLayout, 0, 1, &c->descM, 0, NULL);
            vkCmdPushConstants(g, c->tvLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 32, mp2);
            vkCmdDispatch(g, (uint32_t)((c->srcW + 15) / 16), (uint32_t)((c->srcH + 15) / 16), 1);

            pb.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            pb.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            pb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            pb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(g, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &pb);

            c->pendLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            tset = c->descT2;
            pcs[0] = 0.0f;   /* the interpolated frame IS the blend; tv must not re-mix */
            pcs[3] = 0.0f;
        }

        vkCmdBindPipeline(g, VK_PIPELINE_BIND_POINT_COMPUTE, c->tvPipe);
        vkCmdBindDescriptorSets(g, VK_PIPELINE_BIND_POINT_COMPUTE, c->tvLayout, 0, 1, &tset, 0, NULL);
        vkCmdPushConstants(g, c->tvLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 32, pcs);
        vkCmdDispatch(g, (uint32_t)((c->srcW + 7) / 8), (uint32_t)((c->srcH + 7) / 8), 1);

        {
            VkImageMemoryBarrier ib;
            memset(&ib, 0, sizeof(ib));
            ib.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            ib.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            ib.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib.image = c->demoImg;
            ib.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            ib.subresourceRange.levelCount = 1;
            ib.subresourceRange.layerCount = 1;
            ib.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            ib.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(g, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
            c->demoLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }

        VkRenderPassBeginInfo rbi;
        memset(&rbi, 0, sizeof(rbi));
        rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rbi.renderPass = c->rp;
        rbi.framebuffer = c->fbufs[img];
        rbi.renderArea.extent = c->extent;
        VkClearValue clear;
        memset(&clear, 0, sizeof(clear));
        clear.color.float32[3] = 1.0f;
        rbi.clearValueCount = 1;
        rbi.pClearValues = &clear;
        vkCmdBeginRenderPass(g, &rbi, VK_SUBPASS_CONTENTS_INLINE);

        VkViewport vp;
        memset(&vp, 0, sizeof(vp));
        vp.width = bwf; vp.height = bhf; vp.maxDepth = 1.0f;
        VkRect2D sc2;
        memset(&sc2, 0, sizeof(sc2));
        sc2.extent = c->extent;
        vkCmdSetViewport(g, 0, 1, &vp);
        vkCmdSetScissor(g, 0, 1, &sc2);
        vkCmdBindPipeline(g, VK_PIPELINE_BIND_POINT_GRAPHICS, c->gfxPipe);
        vkCmdBindDescriptorSets(g, VK_PIPELINE_BIND_POINT_GRAPHICS, c->gfxLayout, 0, 1, &c->descG2, 0, NULL);
        float pcg[4] = { sw, sh, 0.0f, 0.0f };
        vkCmdPushConstants(g, c->gfxLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, 16, pcg);
        vkCmdDraw(g, 3, 1, 0, 0);
        vkCmdEndRenderPass(g);

        /* sample the centre of the image about to be presented */
        {
            VkImageMemoryBarrier cb;
            memset(&cb, 0, sizeof(cb));
            cb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            cb.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            cb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            cb.srcQueueFamilyIndex = cb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            cb.image = c->images[img];
            cb.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            cb.subresourceRange.levelCount = 1;
            cb.subresourceRange.layerCount = 1;
            cb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            vkCmdPipelineBarrier(g, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &cb);
            VkBufferImageCopy rg;
            memset(&rg, 0, sizeof(rg));
            rg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            rg.imageSubresource.layerCount = 1;
            rg.imageOffset.x = (int)c->extent.width / 2 - 8;
            rg.imageOffset.y = (int)c->extent.height / 2 - 8;
            rg.imageExtent.width = 16; rg.imageExtent.height = 16; rg.imageExtent.depth = 1;
            vkCmdCopyImageToBuffer(g, c->images[img], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   c->capBuf[c->frame], 1, &rg);
            cb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            cb.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            cb.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            cb.dstAccessMask = 0;
            vkCmdPipelineBarrier(g, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &cb);
        }

        /* after the last slot, this real frame becomes the interpolation source */
        if (sl + 1 == slots) {
            VkImageMemoryBarrier tr[2];
            memset(tr, 0, sizeof(tr));
            tr[0].sType = tr[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            tr[0].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            tr[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            tr[0].srcQueueFamilyIndex = tr[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            tr[0].image = c->rgbaImg;
            tr[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            tr[0].subresourceRange.levelCount = 1;
            tr[0].subresourceRange.layerCount = 1;
            tr[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            tr[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            tr[1] = tr[0];
            tr[1].image = c->prevRealImg;
            tr[1].oldLayout = c->prevRealValid ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                               : VK_IMAGE_LAYOUT_UNDEFINED;
            tr[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            tr[1].srcAccessMask = 0;
            tr[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(g, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, tr);
            VkImageCopy icp;
            memset(&icp, 0, sizeof(icp));
            icp.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            icp.srcSubresource.layerCount = 1;
            icp.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            icp.dstSubresource.layerCount = 1;
            icp.extent.width = (uint32_t)c->srcW;
            icp.extent.height = (uint32_t)c->srcH;
            icp.extent.depth = 1;
            vkCmdCopyImage(g, c->rgbaImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           c->prevRealImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &icp);
            VkImageMemoryBarrier bk;
            memset(&bk, 0, sizeof(bk));
            bk.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            bk.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            bk.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            bk.srcQueueFamilyIndex = bk.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bk.image = c->prevRealImg;
            bk.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            bk.subresourceRange.levelCount = 1;
            bk.subresourceRange.layerCount = 1;
            bk.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            bk.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(g, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &bk);
        }
        vkEndCommandBuffer(g);

        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo si;
        memset(&si, 0, sizeof(si));
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &acqSem;
        si.pWaitDstStageMask = &waitStage;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &g;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &renSem;
        r = vkQueueSubmit(c->queue, 1, &si, c->fence[c->frame]);
        if (r != VK_SUCCESS) { seterr(c, "vkQueueSubmit(gen slot)", (int)r); return 2; }

        VkPresentInfoKHR pi;
        memset(&pi, 0, sizeof(pi));
        pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &renSem;
        pi.swapchainCount = 1;
        pi.pSwapchains = &c->swap;
        pi.pImageIndices = &img;
        LARGE_INTEGER t0, t1;
        QueryPerformanceCounter(&t0);
        QueryPerformanceCounter(&q2);
        r = vkQueuePresentKHR(c->queue, &pi);
        QueryPerformanceCounter(&t1);
        q3 = t1;
        if (trace) fprintf(stderr, "gen[%d]: acq %.2f submit %.2f pres %.2f\n", dbg,
                           (double)(q1.QuadPart - q0.QuadPart) * 1000.0 / (double)freq.QuadPart,
                           (double)(q2.QuadPart - q1.QuadPart) * 1000.0 / (double)freq.QuadPart,
                           (double)(q3.QuadPart - q2.QuadPart) * 1000.0 / (double)freq.QuadPart);
        double ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart;
        if (ms > presMs) presMs = ms;

        vkWaitForFences(c->dev, 1, &c->fence[c->frame], VK_TRUE, 100000000ULL);
        vkResetFences(c->dev, 1, &c->fence[c->frame]);
        c->presents++;
        if ((c->presents % 120) == 0)
            fprintf(stderr, "pace: presented %llu  surplus-dropped %llu  (%.1f%% of arrivals)\n",
                    c->presentedGate, c->dropSurplus,
                    (c->presentedGate + c->dropSurplus)
                        ? 100.0 * (double)c->dropSurplus / (double)(c->presentedGate + c->dropSurplus)
                        : 0.0);

        /* did we just hand the compositor a black image? */
        if (c->capPtr[c->frame]) {
            const unsigned char *px = (const unsigned char *)c->capPtr[c->frame];
            int mx = 0;
            for (int i = 0; i < 16 * 16 * 4; i += 4) {
                int v = px[i] > px[i + 1] ? px[i] : px[i + 1];
                if (px[i + 2] > v) v = px[i + 2];
                if (v > mx) mx = v;
            }
            c->capN++;
            if (mx < 8) {
                c->capBlack++;
                if (c->capBlack <= 5 || (c->capBlack % 50) == 0)
                    fprintf(stderr, "BLACKPRESENT slot %d/%d img %u max %d (black %llu of %llu)\n",
                            sl + 1, slots, img, mx, c->capBlack, c->capN);
            }
        }

        if (trace) fprintf(stderr, "gen[%d]: slot %d/%d alpha=%.2f blend=%d img=%u pres=%.2fms rc=%d\n",
                            dbg, sl + 1, slots, alpha, blend, img, ms, (int)r);
        if (sl + 1 == slots) c->prevRealValid = 1;
        if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) return 1;
        if (r != VK_SUCCESS) { seterr(c, "vkQueuePresentKHR(gen)", (int)r); return 2; }
        }
        /* this frame's real image has become prevReal: the phase loses one interval */
        c->genPhase -= 1.0;
        if (c->genPhase < 0.0) c->genPhase = 0.0;
    }

    c->frameNo++;
    c->frame = (c->frame + 1) % MAX_FRAMES_IN_FLIGHT;
    if (outPresentMs) *outPresentMs = presMs;

    /* self-contained telemetry: source rate in, presented rate out, ratio, latency
       depth. Printed from the module so it is evidence even if no UI reads it. */
    {
        static unsigned long long lastP;
        static double lastT;
        static unsigned long long srcN;
        (void)0;
        double t = qpc_dbl();
        srcN++;
        /*
         * PACING JITTER, not just average fps.
         *
         * Average rate can be exactly 100 while frames land raggedly (7 ms, 13 ms,
         * 10 ms ...) -- and raggedy is what judder looks like. "Frame timing describes
         * how long each frame takes to render, while frame pacing is the consistency
         * of when frames are presented to the display", so measure the interval
         * between presents: mean, standard deviation, worst, and the share that land
         * within 25% of one panel period (i.e. actually on the beat).
         */
        /* NOTE: interval sampling happens at each PRESENT (in the slot loop), not
           here -- sampling per call measured the app's frame gap (16.7 ms) and made
           a correctly paced 100 Hz output look like a 16 ms stutter. */
        if (lastT > 0.0 && t - lastT >= 2.0) {
            double pfps = (double)(c->presents - lastP) / (t - lastT);
            double sfps = (double)srcN / (t - lastT);
            double shz = (c->genSrcMs > 0.0) ? 1000.0 / c->genSrcMs : 0.0;
            double mean = c->paceN ? c->paceSum / (double)c->paceN : 0.0;
            double var  = c->paceN ? (c->paceSum2 / (double)c->paceN) - mean * mean : 0.0;
            double sd   = var > 0.0 ? sqrt(var) : 0.0;
            double panelMs = c->outHz > 1.0 ? 1000.0 / c->outHz : 0.0;
            fprintf(stderr, "gen: src %.2f fps -> presented %.2f fps (ratio %.3f, cap %d) "
                            "srcMeasured %.2f Hz pres %s pace %.2fms sd %.2f max %.2f (on-beat %.0f%%) "
                            "interp %.0f%% (motion %.3f gate %.3f) blackpres %llu/%llu "
                            "phstep %.3f sd %.3f ideal %.3f\n",
                    sfps, pfps, shz > 0.0 ? c->outHz / shz : 0.0, c->genCap, shz,
                    c->presentMode == VK_PRESENT_MODE_MAILBOX_KHR ? "MAILBOX"
                    : c->presentMode == VK_PRESENT_MODE_FIFO_KHR ? "FIFO" : "IMMEDIATE",
                    mean, sd, c->paceMax,
                    (panelMs > 0.0 && c->paceN) ? 100.0 * (double)c->paceOn / (double)c->paceN : 0.0,
                    c->presAll ? 100.0 * (double)c->presBlend / (double)c->presAll : 0.0,
                    c->content.maxBlockDiff, c->motionGate, c->capBlack, c->capN,
                    c->aStepN ? c->aStepSum / c->aStepN : 0.0,
                    (c->aStepN > 1)
                        ? sqrt(fmax(0.0, c->aStepSum2 / c->aStepN -
                                        (c->aStepSum / c->aStepN) * (c->aStepSum / c->aStepN)))
                        : 0.0,
                    (c->genSrcMs > 1.0) ? panelMs / c->genSrcMs : 0.0);
            lastP = c->presents; lastT = t; srcN = 0;
            c->paceSum = c->paceSum2 = c->paceMax = 0.0; c->paceN = c->paceOn = 0;
            c->presAll = c->presBlend = 0;
            c->aStepSum = c->aStepSum2 = 0.0; c->aStepN = 0;
        } else if (lastT <= 0.0) { lastP = c->presents; lastT = t; srcN = 0; }
    }
    return 0;
}

void wubu_vk_set_gen(wubu_vk *c, int on, double outHz) {
    if (!c) return;
    /*
     * Runtime switching is deliberately NOT supported.
     *
     * The present mode is baked into the swapchain, and this HWND refuses a
     * replacement swapchain while the DXGI swapchain still owns the window -- the
     * rebuild returns VK_ERROR_NATIVE_WINDOW_IN_USE_KHR (measured, not assumed).
     * Choosing the wrong mode at create time is recoverable by restarting with
     * WUBU_GEN_HZ set; pretending we can rebuild is not. So this reports the
     * request and leaves the swapchain alone rather than tearing it down.
     */
    VkPresentModeKHR want = on ? VK_PRESENT_MODE_FIFO_KHR : VK_PRESENT_MODE_IMMEDIATE_KHR;
    if (c->presentMode != want) {
        fprintf(stderr, "vk: gen=%d needs present mode %s but the swapchain was created %s; "
                        "set WUBU_GEN_HZ before create (no rebuild on this HWND)\n",
                on ? 1 : 0, want == VK_PRESENT_MODE_FIFO_KHR ? "FIFO" : "IMMEDIATE",
                c->presentMode == VK_PRESENT_MODE_FIFO_KHR ? "FIFO" : "IMMEDIATE");
        return;
    }
    c->genOn = on ? 1 : 0;
    c->outHz = (outHz > 1.0) ? outHz : 0.0;
    c->genAcc = 0.0;
    c->genLastT = 0.0;
    c->prevRealValid = 0;
    fprintf(stderr, "vk: gen %s out %.3f Hz, present FIFO(vsync)\n", c->genOn ? "ON" : "OFF", c->outHz);
}

int wubu_vk_get_gen(const wubu_vk *c) { return c ? c->genOn : 0; }

void wubu_vk_set_panel_ms(wubu_vk *c, double panelMs) {
    if (!c) return;
    if (panelMs < 4.0 || panelMs > 40.0) return;   /* 250 Hz .. 25 Hz sanity */
    c->panelMs = panelMs;
    c->nextTick = 0.0;
}

/*
 * PRESENTATION GRID.
 *
 * The panel does not scan on a round grid: 16.6845 ms per refresh. The card's MEDIAN
 * arrival is 16.357 ms (61.1 Hz), so ~2% of frames have no refresh to land in, and
 * present-on-arrival puts the rest wherever the capture thread happened to wake. The
 * surplus then piles up and is discarded in clumps -- the sub-second stutter that makes
 * 60 on every counter feel like 24-35 fps.
 *
 * 1 = this frame takes the next tick. 0 = it arrived so soon after the last present
 * that a newer frame will beat it to the tick anyway; dropping it here costs one
 * comparison instead of a decode and a blit, and spreads drops evenly instead of
 * clumping them.
 */
static int grid_wait(wubu_vk *c) {
    if (c->panelMs <= 0.0) return 1;
    /*
     * A REPEAT COSTS NOTHING AND MUST COST NOTHING.
     *
     * The card runs its own clock (~61.24 Hz) against a 60 Hz console, so it hands
     * us the same picture twice roughly 1.2 times a second. Holding that repeat is
     * visually free -- the identical image is already on screen -- whereas
     * presenting it (or letting it spend credit) forces the bucket to discard a
     * DIFFERENT frame, and that discarded frame is real motion. That swap, about
     * 1.3 times a second, is the judder every rate counter said could not exist.
     *
     * Never during an OSD: the pill animates over identical content.
     */
    if (c->srcDup && c->osdUntil <= 0.0) { c->dupHeld++; return 0; }
    LARGE_INTEGER f, q; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&q);
    double now = (double)q.QuadPart * 1000.0 / (double)f.QuadPart;

    /*
     * TOKEN BUCKET, NOT A SCHEDULE. No sleeping, no holding, no added latency.
     *
     * MMCSS cut arrival jitter to sd 1.23 ms and made the true rate visible: 61.24 fps
     * from the card into a 59.936 Hz panel. 1.3 frames per second therefore have no
     * refresh to land in. Left to MAILBOX those are discarded whenever a second frame
     * beats the vblank, which happens in clumps -- visible judder.
     *
     * So: earn one panel period of credit per millisecond of real time, spend one
     * period per present. Frames that arrive with no credit are dropped HERE, for one
     * comparison instead of a decode and a blit, and the drops come out evenly spaced
     * (one every ~47 frames at this rate). Holding instead of dropping would add a
     * refresh of latency and measured 24 ms -- the wrong trade, and already rejected.
     */
    if (c->lastPres <= 0.0) { c->lastPres = now; c->credit = 0.0; return 1; }

    double el = now - c->lastPres;
    c->lastPres = now;
    if (el < 0.0) el = 0.0;
    if (el > 3.0 * c->panelMs) el = 3.0 * c->panelMs;   /* after a stall, do not burst */
    c->credit += el;

    if (c->credit < c->panelMs) { c->dropSurplus++; return 0; }
    c->credit -= c->panelMs;
    if (c->credit > c->panelMs) c->credit = c->panelMs;
    c->presentedGate++;
    return 1;
}

/* Output frames presented so far -- the honest measure of frame generation:
   source frames arriving is the app's fps, this is what the panel receives. */
unsigned long long wubu_vk_presents(const wubu_vk *c) { return c ? c->presents : 0; }

/* Measured source rate and the panel/source ratio actually in use. */
void wubu_vk_gen_stats(const wubu_vk *c, double *srcHz, double *ratio) {
    if (srcHz)  *srcHz  = (c && c->genSrcMs > 0.0) ? 1000.0 / c->genSrcMs : 0.0;
    if (ratio)  *ratio  = (c && c->genSrcMs > 0.0) ? c->outHz / (1000.0 / c->genSrcMs) : 0.0;
}

/* Present mode as a short tag for telemetry: "MAIL", "FIFO", "IMMD". */
const char *wubu_vk_present_mode(const wubu_vk *c) {
    if (!c) return "?";
    return c->presentMode == VK_PRESENT_MODE_MAILBOX_KHR ? "MAIL"
         : c->presentMode == VK_PRESENT_MODE_FIFO_KHR ? "FIFO" : "IMMD";
}

/* The capture thread reports whether the frame just handed over repeats the
   previous picture. See grid_wait(). */
void wubu_vk_source_dup(wubu_vk *c, int isDup) {
    if (c) c->srcDup = isDup ? 1 : 0;
}

void wubu_vk_osd(wubu_vk *c, double seconds) {
    if (!c) return;
    c->osdUntil = qpc_dbl() + (seconds > 0.0 ? seconds : 1.8);
}

/*
 * Show arbitrary text in the same television pill F1 uses.
 *
 * The pill is rasterised on the CPU into a host-visible RGBA image and composited by
 * tv.comp, so changing the message is a memcpy plus one one-shot upload -- there is no
 * second pipeline to keep in sync. This is what makes F2 able to answer the key press
 * the way F1 does, instead of only changing the title bar.
 */
void wubu_vk_osd_text(wubu_vk *c, const char *l1, const char *l2, int accent, double seconds) {
    if (!c) return;
    osd_upload(c, l1, l2, accent);
    c->osdUntil = qpc_dbl() + (seconds > 0.0 ? seconds : 2.2);
    fprintf(stderr, "osd: '%s' / '%s' for %.1fs\n", l1 ? l1 : "", l2 ? l2 : "",
            seconds > 0.0 ? seconds : 2.2);
}

void wubu_vk_set_demo(wubu_vk *c, int on) {
    if (!c) return;
    c->demoOn = on ? 1 : 0;
    wubu_vk_osd(c, 1.8);   /* the key must answer visibly */
    /*
     * THE LOOK LIVES HERE. A shopping-wall TV is: sharper edges, punchier colour,
     * and motion smoothing. Sharpen+sat are applied by tv.comp in both the normal
     * and the generated path, so this single switch changes the picture in either
     * mode. Values are deliberately strong enough to be obvious side by side.
     */
    c->tvSharpen = on ? 0.85f : 0.0f;
    c->tvSat     = on ? 1.28f : 1.0f;
    /*
     * Say it on the glass, the way a television does: a translucent pill with the
     * mode name and what it is actually doing. Amber = enhanced, blue = standard.
     */
    if (on) {
        char l2[64];
        snprintf(l2, sizeof l2, "SHARP %d%%   COLOUR %d%%", (int)(c->tvSharpen * 100.0f + 0.5f),
                 (int)((c->tvSat - 1.0f) * 100.0f + 0.5f));
        osd_upload(c, "WUBU  TV MODE  ON", l2, 0xFFB400);
    } else {
        osd_upload(c, "WUBU  TV MODE  OFF", "STANDARD PICTURE", 0x2E7CFF);
    }
    c->pendingValid = 0;
    c->prevRealValid = 0;
}

int wubu_vk_get_demo(const wubu_vk *c) { return c ? c->demoOn : 0; }

void wubu_vk_content_get(wubu_vk *c, wubu_vk_content *out) {
    if (!out) return;
    if (!c) { memset(out, 0, sizeof(*out)); return; }
    *out = c->content;
}

const char *wubu_vk_note(const wubu_vk *c) {
    return c ? c->note : "";
}
