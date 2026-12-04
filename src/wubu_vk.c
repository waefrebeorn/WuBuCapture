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
#include "gen/decode_spv.h"
#include "gen/blit_vert_spv.h"
#include "gen/blit_frag_spv.h"
#include "gen/blockdiff_spv.h"
#include "wubu_cadence.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vulkan/vulkan.h>

#define MAX_FRAMES_IN_FLIGHT 2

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
    struct wubu_cadence *cad;
    wubu_vk_content     content;
    int                frameNo;

    int               srcW, srcH;
    int               fitMode;
    char              note[192];
    char              errmsg[256];
};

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

    c->extent.width  = (caps.currentExtent.width  != UINT32_MAX) ? caps.currentExtent.width  : (uint32_t)w;
    c->extent.height = (caps.currentExtent.height != UINT32_MAX) ? caps.currentExtent.height : (uint32_t)h;

    uint32_t n = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(c->phys, c->surface, &n, NULL);
    VkPresentModeKHR *pm = (VkPresentModeKHR *)calloc(n ? n : 1, sizeof(*pm));
    vkGetPhysicalDeviceSurfacePresentModesKHR(c->phys, c->surface, &n, pm);
    c->presentMode = VK_PRESENT_MODE_FIFO_KHR;
    for (uint32_t i = 0; i < n; i++) if (pm[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) c->presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
    if (c->presentMode != VK_PRESENT_MODE_IMMEDIATE_KHR)
        for (uint32_t i = 0; i < n; i++) if (pm[i] == VK_PRESENT_MODE_MAILBOX_KHR) c->presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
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
    sc.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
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

wubu_vk *wubu_vk_create(void *hwnd, int srcW, int srcH, int fitMode, char *err, int errlen) {
    wubu_vk *c = (wubu_vk *)calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->srcW = srcW; c->srcH = srcH; c->fitMode = fitMode;
    c->srcBytes = (VkDeviceSize)srcW * srcH * 2;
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

    if (make_swapchain(c, srcW, srcH)) goto fail;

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
    }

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

    /* descriptor pool + sets */
    {
        VkDescriptorPoolSize ps[3];
        memset(ps, 0, sizeof(ps));
        ps[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; ps[0].descriptorCount = 8;
        ps[1].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; ps[1].descriptorCount = 2;
        ps[2].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; ps[2].descriptorCount = 2;
        VkDescriptorPoolCreateInfo pi;
        memset(&pi, 0, sizeof(pi));
        pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        pi.maxSets = 6;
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
    }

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
        }
    }

    {
        VkPhysicalDeviceProperties pp;
        vkGetPhysicalDeviceProperties(c->phys, &pp);
        const char *pmname = (c->presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR) ? "IMMEDIATE"
                           : (c->presentMode == VK_PRESENT_MODE_MAILBOX_KHR) ? "MAILBOX" : "FIFO";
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
    uint32_t w = (caps.currentExtent.width  != UINT32_MAX) ? caps.currentExtent.width  : (uint32_t)width;
    uint32_t h = (caps.currentExtent.height != UINT32_MAX) ? caps.currentExtent.height : (uint32_t)height;
    if (w == c->extent.width && h == c->extent.height) return 0;
    vkDeviceWaitIdle(c->dev);
    uint32_t ow = c->extent.width, oh = c->extent.height;
    destroy_swapchain(c);
    int rc = make_swapchain(c, (int)w, (int)h);
    printf("vk: swapchain %ux%u -> %ux%u (requested %dx%d) rc=%d\n",
           ow, oh, c->extent.width, c->extent.height, width, height, rc);
    return rc;
}

int wubu_vk_frame(wubu_vk *c, const void *yuy2, int pitch, int fitMode, double *outPresentMs) {
    if (!c) return 1;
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
        wubu_cad_frame(c->cad, maxd, meand, (double)qn.QuadPart / (double)f.QuadPart, &cr);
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
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c->gfxLayout, 0, 1, &c->descG, 0, NULL);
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
    return 0;
}

void wubu_vk_content_get(wubu_vk *c, wubu_vk_content *out) {
    if (!out) return;
    if (!c) { memset(out, 0, sizeof(*out)); return; }
    *out = c->content;
}

const char *wubu_vk_note(const wubu_vk *c) {
    return c ? c->note : "";
}
