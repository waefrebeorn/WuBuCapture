/*
 * vk_interop_probe.c -- proves the one seam the TV-demo mode stands on:
 *
 *      D3D11 texture  ->  NT shared handle  ->  Vulkan image  ->  compute write
 *                     ->  Vulkan readback  ->  D3D11 readback
 *
 * Nothing here is decorative. Every stage is checked against an exact expected
 * value, because "the picture looked right" is not evidence that a 3440x1440
 * BGRA surface survived a cross-API import with the right stride, channel order
 * and memory type. If this probe prints MISMATCH, the whole TV-demo design is
 * built on sand and must be redone; it prints PASS only when every byte of the
 * inverse transform matches the CPU reference exactly.
 *
 * Deliberately standalone: no capture, no swap chain, no timing. WuBuCapture
 * itself is not touched until this passes.
 */
#define VK_USE_PLATFORM_WIN32_KHR
#define COBJMACROS 1
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vulkan/vulkan.h>

#include "tv_probe_spv.h"   /* static const uint32_t tv_probe_spv[]; */

#define PW 256
#define PH 256
#define FAIL(...) do { printf("FAIL: " __VA_ARGS__); printf("\n"); return 1; } while (0)

static unsigned char g_src[PW * PH * 4];

/* A gradient with all four channels distinct, so a channel swap (BGRA vs RGBA)
   or a wrong stride cannot pass by luck. */
static void fill_source(void) {
    for (int y = 0; y < PH; y++) {
        for (int x = 0; x < PW; x++) {
            unsigned char *p = &g_src[(y * PW + x) * 4];
            p[0] = (unsigned char)(x);          /* B */
            p[1] = (unsigned char)(y);          /* G */
            p[2] = (unsigned char)((x + y) & 0xff); /* R */
            p[3] = 255;                          /* A */
        }
    }
}

int main(void) {
    HRESULT hr;
    fill_source();

    /* ---------------- D3D11 side ---------------- */
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    D3D_FEATURE_LEVEL fl;
    hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL,
                           D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0,
                           D3D11_SDK_VERSION, &dev, &fl, &ctx);
    if (FAILED(hr)) FAIL("D3D11CreateDevice hr=0x%08lx", (unsigned long)hr);

    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = PW; td.Height = PH; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;
    /* MEASURED (tools/d3d11_share_probe.c): D3D11_RESOURCE_MISC_SHARED_NTHANDLE on its
       own makes CreateTexture2D return 0x80070057 (E_INVALIDARG) on this driver; it is
       only accepted together with SHARED_KEYEDMUTEX. The keyed mutex then also means
       D3D11 must AcquireSync around its own access, which is why the readback below
       takes key 0 first. */
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

    D3D11_SUBRESOURCE_DATA init;
    memset(&init, 0, sizeof(init));
    init.pSysMem = g_src;
    init.SysMemPitch = PW * 4;

    ID3D11Texture2D *tex = NULL;
    hr = ID3D11Device_CreateTexture2D(dev, &td, &init, &tex);
    if (FAILED(hr)) {
        printf("note: UAV bind rejected (0x%08lx), retrying without\n", (unsigned long)hr);
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        hr = ID3D11Device_CreateTexture2D(dev, &td, &init, &tex);
        if (FAILED(hr)) FAIL("CreateTexture2D hr=0x%08lx", (unsigned long)hr);
    }

    IDXGIResource1 *res1 = NULL;
    hr = ID3D11Texture2D_QueryInterface(tex, &IID_IDXGIResource1, (void **)&res1);
    if (FAILED(hr) || !res1) FAIL("QueryInterface(IDXGIResource1) hr=0x%08lx", (unsigned long)hr);

    HANDLE ntHandle = NULL;
    hr = IDXGIResource1_CreateSharedHandle(res1, NULL, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, NULL, &ntHandle);
    if (FAILED(hr) || !ntHandle) FAIL("CreateSharedHandle hr=0x%08lx", (unsigned long)hr);
    printf("d3d11: %ux%u BGRA8 shared as NT handle %p\n", PW, PH, (void *)ntHandle);

    ID3D11DeviceContext_Flush(ctx);   /* make the initial contents visible */

    /* ---------------- Vulkan side ---------------- */
    VkApplicationInfo ai;
    memset(&ai, 0, sizeof(ai));
    ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    ai.pApplicationName = "wubucapture-interop-probe";
    ai.apiVersion = VK_API_VERSION_1_1;

    const char *instExt[] = { VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME };
    VkInstanceCreateInfo ici;
    memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &ai;
    ici.enabledExtensionCount = 1;
    ici.ppEnabledExtensionNames = instExt;

    VkInstance inst = VK_NULL_HANDLE;
    VkResult vr = vkCreateInstance(&ici, NULL, &inst);
    if (vr != VK_SUCCESS) FAIL("vkCreateInstance %d", (int)vr);

    uint32_t ndev = 0;
    vkEnumeratePhysicalDevices(inst, &ndev, NULL);
    if (!ndev) FAIL("no Vulkan physical devices");
    VkPhysicalDevice *phys = (VkPhysicalDevice *)calloc(ndev, sizeof(*phys));
    vkEnumeratePhysicalDevices(inst, &ndev, phys);

    VkPhysicalDevice       chosen = VK_NULL_HANDLE;
    uint32_t               qfam = 0;
    VkPhysicalDeviceProperties props;
    for (uint32_t i = 0; i < ndev; i++) {
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(phys[i], &qn, NULL);
        VkQueueFamilyProperties *qf = (VkQueueFamilyProperties *)calloc(qn, sizeof(*qf));
        vkGetPhysicalDeviceQueueFamilyProperties(phys[i], &qn, qf);

        uint32_t extn = 0;
        vkEnumerateDeviceExtensionProperties(phys[i], NULL, &extn, NULL);
        VkExtensionProperties *ext = (VkExtensionProperties *)calloc(extn, sizeof(*ext));
        vkEnumerateDeviceExtensionProperties(phys[i], NULL, &extn, ext);
        int has_win32 = 0;
        for (uint32_t e = 0; e < extn; e++)
            if (!strcmp(ext[e].extensionName, VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME)) has_win32 = 1;

        for (uint32_t q = 0; q < qn; q++) {
            if ((qf[q].queueFlags & VK_QUEUE_COMPUTE_BIT) && has_win32) {
                chosen = phys[i];
                qfam = q;
                vkGetPhysicalDeviceProperties(phys[i], &props);
                printf("vulkan: using '%s' (api %u.%u.%u) queue family %u\n", props.deviceName,
                       VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion),
                       VK_VERSION_PATCH(props.apiVersion), qfam);
                break;
            }
        }
        free(qf); free(ext);
        if (chosen) break;
    }
    if (!chosen) FAIL("no physical device with compute + VK_KHR_external_memory_win32");

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci;
    memset(&qci, 0, sizeof(qci));
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = qfam;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    const char *devExt[] = {
        VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
        VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
    };
    VkDeviceCreateInfo dci;
    memset(&dci, 0, sizeof(dci));
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 2;
    dci.ppEnabledExtensionNames = devExt;

    VkDevice vdev = VK_NULL_HANDLE;
    vr = vkCreateDevice(chosen, &dci, NULL, &vdev);
    if (vr != VK_SUCCESS) FAIL("vkCreateDevice %d", (int)vr);
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(vdev, qfam, 0, &queue);

    PFN_vkGetMemoryWin32HandlePropertiesKHR pGetMemProps =
        (PFN_vkGetMemoryWin32HandlePropertiesKHR)vkGetDeviceProcAddr(vdev, "vkGetMemoryWin32HandlePropertiesKHR");
    if (!pGetMemProps) FAIL("vkGetMemoryWin32HandlePropertiesKHR missing");

    VkMemoryWin32HandlePropertiesKHR hp;
    memset(&hp, 0, sizeof(hp));
    hp.sType = VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR;
    vr = pGetMemProps(vdev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT, ntHandle, &hp);
    if (vr != VK_SUCCESS) FAIL("vkGetMemoryWin32HandlePropertiesKHR %d", (int)vr);
    printf("vulkan: handle memoryTypeBits=0x%08x\n", hp.memoryTypeBits);

    VkExternalMemoryImageCreateInfo emi;
    memset(&emi, 0, sizeof(emi));
    emi.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;

    VkImageCreateInfo ic;
    memset(&ic, 0, sizeof(ic));
    ic.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ic.pNext = &emi;
    ic.imageType = VK_IMAGE_TYPE_2D;
    ic.format = VK_FORMAT_B8G8R8A8_UNORM;
    ic.extent.width = PW; ic.extent.height = PH; ic.extent.depth = 1;
    ic.mipLevels = 1; ic.arrayLayers = 1;
    ic.samples = VK_SAMPLE_COUNT_1_BIT;
    ic.tiling = VK_IMAGE_TILING_OPTIMAL;
    ic.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ic.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ic.initialLayout = VK_IMAGE_LAYOUT_GENERAL;   /* D3D11 has no layouts; stay GENERAL */

    VkImage img = VK_NULL_HANDLE;
    vr = vkCreateImage(vdev, &ic, NULL, &img);
    if (vr != VK_SUCCESS) FAIL("vkCreateImage %d", (int)vr);

    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(vdev, img, &mr);

    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(chosen, &mp);
    uint32_t mt = 0;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((hp.memoryTypeBits & (1u << i)) && (mr.memoryTypeBits & (1u << i))) { mt = i; break; }
    }
    if (!mt && !(hp.memoryTypeBits & 1)) { mt = 0; }
    printf("vulkan: image req size=%llu memoryType=%u\n", (unsigned long long)mr.size, mt);

    VkMemoryDedicatedAllocateInfo ded;
    memset(&ded, 0, sizeof(ded));
    ded.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    ded.image = img;

    VkImportMemoryWin32HandleInfoKHR imp;
    memset(&imp, 0, sizeof(imp));
    imp.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR;
    imp.pNext = &ded;
    imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
    imp.handle = ntHandle;

    VkMemoryAllocateInfo mai;
    memset(&mai, 0, sizeof(mai));
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.pNext = &imp;
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = mt;

    VkDeviceMemory mem = VK_NULL_HANDLE;
    vr = vkAllocateMemory(vdev, &mai, NULL, &mem);
    if (vr != VK_SUCCESS) FAIL("vkAllocateMemory(import) %d", (int)vr);
    vr = vkBindImageMemory(vdev, img, mem, 0);
    if (vr != VK_SUCCESS) FAIL("vkBindImageMemory %d", (int)vr);
    printf("vulkan: imported D3D11 allocation into a Vulkan image\n");

    VkImageViewCreateInfo vci;
    memset(&vci, 0, sizeof(vci));
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = img;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = VK_FORMAT_B8G8R8A8_UNORM;
    vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vci.subresourceRange.levelCount = 1;
    vci.subresourceRange.layerCount = 1;
    VkImageView view = VK_NULL_HANDLE;
    vr = vkCreateImageView(vdev, &vci, NULL, &view);
    if (vr != VK_SUCCESS) FAIL("vkCreateImageView %d", (int)vr);

    /* descriptor + pipeline */
    VkDescriptorSetLayoutBinding b;
    memset(&b, 0, sizeof(b));
    b.binding = 0;
    b.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

    VkDescriptorSetLayoutCreateInfo dsl;
    memset(&dsl, 0, sizeof(dsl));
    dsl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dsl.bindingCount = 1;
    dsl.pBindings = &b;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    vr = vkCreateDescriptorSetLayout(vdev, &dsl, NULL, &setLayout);
    if (vr != VK_SUCCESS) FAIL("vkCreateDescriptorSetLayout %d", (int)vr);

    VkPipelineLayoutCreateInfo pli;
    memset(&pli, 0, sizeof(pli));
    pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &setLayout;
    VkPipelineLayout playout = VK_NULL_HANDLE;
    vr = vkCreatePipelineLayout(vdev, &pli, NULL, &playout);
    if (vr != VK_SUCCESS) FAIL("vkCreatePipelineLayout %d", (int)vr);

    VkShaderModuleCreateInfo smi;
    memset(&smi, 0, sizeof(smi));
    smi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smi.codeSize = sizeof(tv_probe_spv);
    smi.pCode = tv_probe_spv;
    VkShaderModule sm = VK_NULL_HANDLE;
    vr = vkCreateShaderModule(vdev, &smi, NULL, &sm);
    if (vr != VK_SUCCESS) FAIL("vkCreateShaderModule %d", (int)vr);

    VkComputePipelineCreateInfo cpci;
    memset(&cpci, 0, sizeof(cpci));
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = sm;
    cpci.stage.pName = "main";
    cpci.layout = playout;
    VkPipeline pipe = VK_NULL_HANDLE;
    vr = vkCreateComputePipelines(vdev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe);
    if (vr != VK_SUCCESS) FAIL("vkCreateComputePipelines %d", (int)vr);

    VkDescriptorPoolSize ps;
    memset(&ps, 0, sizeof(ps));
    ps.type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    ps.descriptorCount = 1;
    VkDescriptorPoolCreateInfo dpi;
    memset(&dpi, 0, sizeof(dpi));
    dpi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpi.maxSets = 1;
    dpi.poolSizeCount = 1;
    dpi.pPoolSizes = &ps;
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    vr = vkCreateDescriptorPool(vdev, &dpi, NULL, &dpool);
    if (vr != VK_SUCCESS) FAIL("vkCreateDescriptorPool %d", (int)vr);

    VkDescriptorSetAllocateInfo dsai;
    memset(&dsai, 0, sizeof(dsai));
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = dpool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &setLayout;
    VkDescriptorSet dset = VK_NULL_HANDLE;
    vr = vkAllocateDescriptorSets(vdev, &dsai, &dset);
    if (vr != VK_SUCCESS) FAIL("vkAllocateDescriptorSets %d", (int)vr);

    VkDescriptorImageInfo dii;
    memset(&dii, 0, sizeof(dii));
    dii.imageView = view;
    dii.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkWriteDescriptorSet wds;
    memset(&wds, 0, sizeof(wds));
    wds.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wds.dstSet = dset;
    wds.dstBinding = 0;
    wds.descriptorCount = 1;
    wds.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    wds.pImageInfo = &dii;
    vkUpdateDescriptorSets(vdev, 1, &wds, 0, NULL);

    /* readback buffer (host visible) */
    VkBufferCreateInfo bci;
    memset(&bci, 0, sizeof(bci));
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = (VkDeviceSize)PW * PH * 4;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer rbuf = VK_NULL_HANDLE;
    vr = vkCreateBuffer(vdev, &bci, NULL, &rbuf);
    if (vr != VK_SUCCESS) FAIL("vkCreateBuffer %d", (int)vr);

    VkMemoryRequirements bmr;
    vkGetBufferMemoryRequirements(vdev, rbuf, &bmr);
    uint32_t bmt = 0;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((bmr.memoryTypeBits & (1u << i)) &&
            (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
            (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) { bmt = i; break; }
    }
    VkMemoryAllocateInfo bmai;
    memset(&bmai, 0, sizeof(bmai));
    bmai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    bmai.allocationSize = bmr.size;
    bmai.memoryTypeIndex = bmt;
    VkDeviceMemory bmem = VK_NULL_HANDLE;
    vr = vkAllocateMemory(vdev, &bmai, NULL, &bmem);
    if (vr != VK_SUCCESS) FAIL("vkAllocateMemory(readback) %d", (int)vr);
    vkBindBufferMemory(vdev, rbuf, bmem, 0);

    /* command recording */
    VkCommandPoolCreateInfo cpi;
    memset(&cpi, 0, sizeof(cpi));
    cpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpi.queueFamilyIndex = qfam;
    VkCommandPool cpool = VK_NULL_HANDLE;
    vr = vkCreateCommandPool(vdev, &cpi, NULL, &cpool);
    if (vr != VK_SUCCESS) FAIL("vkCreateCommandPool %d", (int)vr);

    VkCommandBufferAllocateInfo cbai;
    memset(&cbai, 0, sizeof(cbai));
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = cpool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    vr = vkAllocateCommandBuffers(vdev, &cbai, &cb);
    if (vr != VK_SUCCESS) FAIL("vkAllocateCommandBuffers %d", (int)vr);

    VkCommandBufferBeginInfo cbb;
    memset(&cbb, 0, sizeof(cbb));
    cbb.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbb.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb, &cbb);

    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, playout, 0, 1, &dset, 0, NULL);
    vkCmdDispatch(cb, PW / 8, PH / 8, 1);

    VkMemoryBarrier mb;
    memset(&mb, 0, sizeof(mb));
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 1, &mb, 0, NULL, 0, NULL);

    VkBufferImageCopy bic;
    memset(&bic, 0, sizeof(bic));
    bic.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bic.imageSubresource.layerCount = 1;
    bic.imageExtent.width = PW;
    bic.imageExtent.height = PH;
    bic.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, rbuf, 1, &bic);
    vkEndCommandBuffer(cb);

    VkSubmitInfo si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    vr = vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
    if (vr != VK_SUCCESS) FAIL("vkQueueSubmit %d", (int)vr);
    vr = vkQueueWaitIdle(queue);
    if (vr != VK_SUCCESS) FAIL("vkQueueWaitIdle %d", (int)vr);

    /* ---------------- verification 1: Vulkan saw the D3D11 pixels ---------------- */
    void *mapped = NULL;
    vr = vkMapMemory(vdev, bmem, 0, VK_WHOLE_SIZE, 0, &mapped);
    if (vr != VK_SUCCESS) FAIL("vkMapMemory %d", (int)vr);

    unsigned char *out = (unsigned char *)mapped;
    long bad = 0, total = PW * PH;
    for (int y = 0; y < PH; y++) {
        for (int x = 0; x < PW; x++) {
            const unsigned char *s = &g_src[(y * PW + x) * 4];
            const unsigned char *o = &out[(y * PW + x) * 4];
            /* shader wrote inverse of B,G,R; alpha untouched */
            if (o[0] != (unsigned char)(255 - s[0]) ||
                o[1] != (unsigned char)(255 - s[1]) ||
                o[2] != (unsigned char)(255 - s[2]) ||
                o[3] != s[3]) {
                if (bad < 3)
                    printf("  mismatch at (%d,%d): got %u,%u,%u,%u want %u,%u,%u,%u\n",
                           x, y, o[0], o[1], o[2], o[3],
                           255 - s[0], 255 - s[1], 255 - s[2], s[3]);
                bad++;
            }
        }
    }
    vkUnmapMemory(vdev, bmem);
    printf("check 1 (vulkan compute inverse of D3D11 source): %ld/%ld pixels wrong\n", bad, total);
    if (bad) { printf("RESULT: MISMATCH\n"); return 2; }

    /* ---------------- verification 2: D3D11 can read Vulkan's writes ---------------- */
    D3D11_TEXTURE2D_DESC sd;
    memset(&sd, 0, sizeof(sd));
    sd.Width = PW; sd.Height = PH; sd.MipLevels = 1; sd.ArraySize = 1;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *stage = NULL;
    hr = ID3D11Device_CreateTexture2D(dev, &sd, NULL, &stage);
    if (FAILED(hr)) FAIL("staging CreateTexture2D hr=0x%08lx", (unsigned long)hr);

    IDXGIKeyedMutex *km = NULL;
    hr = ID3D11Texture2D_QueryInterface(tex, &IID_IDXGIKeyedMutex, (void **)&km);
    if (FAILED(hr) || !km) FAIL("QueryInterface(IDXGIKeyedMutex) hr=0x%08lx", (unsigned long)hr);
    hr = IDXGIKeyedMutex_AcquireSync(km, 0, 2000);
    if (FAILED(hr)) FAIL("AcquireSync hr=0x%08lx", (unsigned long)hr);
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)stage, (ID3D11Resource *)tex);
    D3D11_MAPPED_SUBRESOURCE ms;
    hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)stage, 0, D3D11_MAP_READ, 0, &ms);
    if (FAILED(hr)) FAIL("Map hr=0x%08lx", (unsigned long)hr);

    long bad2 = 0;
    for (int y = 0; y < PH; y++) {
        const unsigned char *row = (const unsigned char *)ms.pData + (size_t)y * ms.RowPitch;
        for (int x = 0; x < PW; x++) {
            const unsigned char *s = &g_src[(y * PW + x) * 4];
            const unsigned char *o = &row[x * 4];
            if (o[0] != (unsigned char)(255 - s[0]) || o[1] != (unsigned char)(255 - s[1]) ||
                o[2] != (unsigned char)(255 - s[2])) bad2++;
        }
    }
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)stage, 0);
    IDXGIKeyedMutex_ReleaseSync(km, 0);
    printf("check 2 (D3D11 read back of vulkan output): %ld/%ld pixels wrong\n", bad2, total);
    if (bad2) { printf("RESULT: MISMATCH\n"); return 2; }

    printf("rowPitch=%u (tight=%u)\n", (unsigned)ms.RowPitch, (unsigned)(PW * 4));
    printf("RESULT: PASS — D3D11 -> Vulkan compute -> D3D11 survived with exact pixels\n");
    return 0;
}
